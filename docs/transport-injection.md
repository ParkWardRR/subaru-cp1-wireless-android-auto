# Transport Injection: How to Replace USB with Wi-Fi

This is the core technical mechanism for adding wireless Android Auto to the CP1.
The head unit's Android Auto binary (`androidauto_ps`) uses a C++ class called
`Transport` to read and write bytes to your phone. Today, the only implementation
of `Transport` is `AoapTransport`, which talks over USB. We write a new
`WifiTransport` that talks over a TCP socket instead.

Everything in this document comes from reverse engineering firmware
`Version13(RC2304)_F31BMM151-680`. Binaries analyzed:
`libaauto-aoap-transport.so` (27 KB), `libaauto-receiver.so` (1.9 MB),
`libaauto-developers-auth.so` (12 KB), `androidauto_ps` (3.7 MB).

---

## The Transport vtable

A "vtable" is how C++ implements polymorphism. When `androidauto_ps` calls
`transport->read(...)`, the CPU looks up which `read` function to actually call
from a table of function pointers. This table was dumped from the firmware binary:

```
Vtable address: 0x3675405130 (in libaauto-aoap-transport.so)

  [0] AoapTransport::~AoapTransport()      @ 0x3675204020   (destructor)
  [1] AoapTransport::~AoapTransport() D0   @ 0x3675204530   (deleting destructor)
  [2] AoapTransport::abortReads()          @ 0x36752019f0
  [3] AoapTransport::read(void*, ulong)    @ 0x3675202630
  [4] AoapTransport::write(void*, ulong)   @ 0x3675202a40
```

That's it: **5 virtual methods**. A `WifiTransport` only needs to override these 5.

### What each method does

| # | Method | Signature | Purpose |
|---|--------|-----------|---------|
| 0 | destructor | `~Transport()` | Clean up when the transport is destroyed |
| 1 | deleting destructor | `~Transport()` | Same, but also frees the memory (C++ ABI detail) |
| 2 | `abortReads` | `void abortReads()` | Cancel any in-progress `read()` call (used during shutdown) |
| 3 | `read` | `long read(void* buf, ulong len)` | Read bytes from the phone into `buf`. Called by GalReceiver's reader thread in a loop. Returns the number of bytes read, or negative on error. |
| 4 | `write` | `long write(const void* buf, ulong len)` | Write bytes to the phone from `buf`. Called by GalReceiver's writer thread. Returns the number of bytes written, or negative on error. |

### Non-virtual methods (inherited from Transport base class)

These are already implemented in `libaauto-receiver.so`. A `WifiTransport` inherits
them for free — no need to rewrite:

```cpp
void start();                              // spawn the reader and writer threads
void start(int, int, int, int);            // start with specific fd/params
void requestStop();                        // ask the threads to stop
void waitForExit();                        // block until threads exit
void notifyStatus(GalReceiverTransportStatus);  // report connection status changes
long readOrFail(void*, ulong);             // wrapper: calls read(), handles errors
long writeOrFail(void*, ulong);            // wrapper: calls write(), handles errors
```

### Constructor contract

The existing USB transport is constructed like this:

```cpp
AoapTransport(shared_ptr<GalReceiver> rx, aoapTransportInfo_t* info);
```

It stores the `GalReceiver` pointer and uses it to push data upstream. Our Wi-Fi
transport follows the same pattern:

```cpp
WifiTransport(shared_ptr<GalReceiver> rx, int socket_fd);
```

---

## WifiTransport implementation sketch

```cpp
class WifiTransport : public Transport {
    int sockfd;                           // TCP socket to the phone
    std::shared_ptr<GalReceiver> rx;

public:
    WifiTransport(std::shared_ptr<GalReceiver> rx, int sockfd)
        : rx(rx), sockfd(sockfd) {}

    ~WifiTransport() override {
        if (sockfd >= 0) close(sockfd);
    }

    void abortReads() override {
        // Unblock any recv() call waiting for data
        shutdown(sockfd, SHUT_RD);
    }

    long read(void* buf, ulong len) override {
        // Read bytes from the phone over Wi-Fi (TCP)
        // GalReceiver's reader thread calls this in a loop
        ssize_t n = recv(sockfd, buf, len, 0);
        return n;  // GalReceiver copies into IoBuffer via queueIncoming
    }

    long write(const void* buf, ulong len) override {
        // Write bytes to the phone over Wi-Fi (TCP)
        // GalReceiver's writer thread calls this
        return send(sockfd, buf, len, 0);
    }
};
```

**Note on `queueIncoming`:** From disassembly of `GalReceiver::queueIncoming(void*, ulong)`:

```
1. Allocate IoBuffer (0x20 bytes): {data_ptr, len, offset=0, capacity=len}
2. malloc(len); memcpy(src_buf, data, len)
3. ChannelManager::queueIncoming(shared_ptr<IoBuffer>)
4. Refcount cleanup
```

Transport's `read()` returns bytes to the caller (GalReceiver's reader thread).
GalReceiver then copies them into an `IoBuffer` and passes them to `ChannelManager`
for framing, decryption, and protobuf parsing. The Transport does **not** need to
call `queueIncoming` itself — that's handled by the existing reader thread.

---

## TLS: runs above Transport — no changes needed

TLS (the encryption layer) is handled entirely by `GalReceiver`'s `SslWrapper`
class, **not** by the Transport. The Wi-Fi Transport only carries ciphertext
(already-encrypted bytes) — exactly the same as the USB Transport does today.

### How TLS is set up

During session startup, `Session::AuthenticatorSetup()` loads TLS certificates
and passes them to `SslWrapper::init()`:

```cpp
// SslWrapper API (from libaauto-receiver.so)
SslWrapper();
void init(const string& rootCert, const string& clientCert, const string& privateKey);
void shutdown();
void handshake(const void* data, ulong len, IoBuffer* out);
void verifyPeer();
void encryptionPipelineEnqueue(void*, ulong);
void encryptionPipelineDequeue(void*, ulong);
void decryptionPipelineEnqueue(void*, ulong);
void decryptionPipelineDequeue(void*, ulong);
```

Uses **OpenSSL 1.0.2d** (`SSL_CTX_use_certificate`, `SSL_CTX_use_PrivateKey`,
`PEM_read_bio_PrivateKey`, `PEM_read_bio_X509`, `SSL_do_handshake`, `SSL_read`).

### Two certificate sources

| Authenticator class | Library | Where certs come from |
|--------------------|---------|-----------------------|
| `DevelopersAuthenticator` | `libaauto-developers-auth.so` (12 KB) | **Embedded directly in the .so file** |
| `FSAuthenticator` | `libaauto-fs-auth.so` (16 KB) | Loaded from filesystem paths |

Production uses `DevelopersAuthenticator`. The embedded certificates were extracted:

| PEM | Type | Subject / Issuer | Validity |
|-----|------|------------------|----------|
| Root cert (1,284 bytes) | X.509 Certificate | `O=Google Automotive Link, L=Mountain View` (self-signed) | 2014-06-06 to 2044-06-05 |
| Client cert (1,146 bytes) | X.509 Certificate | `O=Google-Linux-Reference`, signed by Google Automotive Link | 2014-08-12 to 2044-08-11 |
| Private key (1,703 bytes) | RSA Private Key | Matches the client cert | -- |

These are stored as PEM strings in the `.rodata` section of `libaauto-developers-auth.so`
and accessed via `getRootCert()`, `getClientCert()`, `getPrivateKey()`.

Emulation confirmed this works: `SslWrapper::init(root=1284, client=1146, key=1703)`
returned exit code 0 on an x86_64 Linux test machine using the extracted firmware
libraries.

**Bottom line:** A `WifiTransport` does not touch TLS at all. The same embedded
Google certificates authenticate the connection regardless of whether the bytes
travel over USB or Wi-Fi.

---

## The startAoap sequence: what happens when a phone connects

When a USB phone is plugged in, `androidauto_ps` runs this sequence (reconstructed
from disassembly and log strings at entry point
`CAndroidautoAccessorAauto::startAoap(t_usbDeviceInformation&)` @ `0x646e50`):

```
Step  What happens                                    Wi-Fi change?
----  ----------------------------------------------- ----------------
 1.   Session::Session(t_usbDeviceInformation)         Use WifiInfo
 2.   Session::AuthenticatorSetup()                    Same (loads Google PEMs)
        |-- DevelopersAuthenticator::setCertificates()
        |-- SslWrapper::init(rootCert, clientCert, privateKey)
 3.   Session::InitGALReciver(info)                    Same
        |-- GalReceiver::init(callbacks)
        |   |-- ChannelManager::init(MessageRouter*)
        |   |-- MessageRouter::init(ChannelManager*)
        |   |-- GalReceiver::registerService(Controller)
        |   |-- MessageRouter::setupMapping(0, 0)
        |   |-- ChannelManager::registerChannel(0, 0x80)
        |-- store IControllerCallbacks
 4.   Register all endpoints (each: construct + registerCallbacks + registerService):
        |-- BluetoothEndpoint
        |-- PhoneStatusEndpoint
        |-- AlsaAudioSink (48 kHz stereo PCM — media)
        |-- AlsaAudioSink (16 kHz mono — navigation guidance)
        |-- AlsaAudioSource (microphone)
        |-- WaylandInputSource (touchscreen)
        |-- MediaPlaybackStatusEndpoint
        |-- NavigationStatusEndpoint
        |-- GstreamerVideoSink (mfxdecode -> waylandsink)
        |-- SensorSourceEndpoint
        |-- KeycodeSourceEndpoint                      Same (all endpoints unchanged)
 5.   setSessionConfiguration                          Same
 6.   AoapDevice::switchDevice(info, timeout)          SKIP (no USB to switch)
      AoapTransport(galReceiver, transportInfo)        REPLACE: WifiTransport(rx, sockfd)
      Transport::start()                               Same
 7.   GalReceiver::start()                             Same
        --> spawns GalReaderThread, GalWriterThread, WorkQueueThread
 8.   Publish _State via ServiceFacade                 Same
        --> HMI switches to Android Auto view
```

**Only step 6 changes.** Steps 1--5 and 7--8 are identical. The USB-specific
`AoapDevice::switchDevice` call (which puts the phone into Android Open Accessory
mode) is skipped because there's no USB connection. The `AoapTransport` constructor
is replaced with `WifiTransport`. Everything else runs exactly as before.

### USB state machine states (all, from firmware strings)

```
EnterAapConnectingState           EnterGalReceiverConnectingState
EnterConfirmToConnectingState     EnterScrWaitForPlaybackStopState
EnterConnectedState               EnterStartAoapModeState
EnterDisconnectedState            EnterSwitchingAoapModeState
EnterDisconnectingState           EnterWaitingForServiceStartState
EnterFrxJudgingState
```

For Wi-Fi, we bypass the USB state machine entirely and go straight to
`EnterGalReceiverConnectingState` -> `EnterConnectedState`.

---

## GalReceiver: the complete API

`GalReceiver` is the core of Google's Android Auto protocol. It handles TLS,
protocol framing, channel multiplexing, and routing messages to endpoints (video,
audio, touch, etc.). Here is its complete public API extracted via `nm -D`:

```cpp
void init(const shared_ptr<IControllerCallbacks>& callbacks);
void start();                                              // spawn reader/writer/work threads
void shutdown();
void prepareShutdown();
void queueIncoming(const void* data, ulong len);           // Transport feeds raw bytes here
void queueIncoming(const shared_ptr<IoBuffer>& buf);       // alternate: pre-wrapped buffer
ProtocolEndpointBase* registerService(ProtocolEndpointBase* ep);  // register a channel endpoint
IoBuffer* allocateBuffer(ulong size);
Frame* getEncodedFrame(IoBuffer* buf);
ulong getAdditionalBytesToRead(uchar* hint);
```

### `init()` internals (from disassembly)

```
ChannelManager::init(MessageRouter*)
MessageRouter::init(ChannelManager*)
GalReceiver::registerService(Controller*)       // the control channel (channel 0)
MessageRouter::setupMapping(0, 0)
ChannelManager::registerChannel(0, -128)        // channel 0, type 0x80
store callbacks at this+0x1a90/0x1a98
```

---

## The protocol stack

Data flows through these layers between the phone and the head unit:

```
Protobuf messages (ServiceDiscovery, ChannelOpen, VideoConfig, TouchEvent, ...)
    | marshallProto / routeMessage
    v
MessageRouter (demuxes channels --> ProtocolEndpointBase subclasses)
    |
    v
ChannelManager (custom framing: FRAG_FIRST / FRAG_MORE, length-prefixed)
    |
    v
GalReceiver threads: GalReaderThread, GalWriterThread, WorkQueueThread
    |
    v
SslWrapper (TLS 1.x, OpenSSL 1.0.2d, Google Automotive Link certs)
    |
    v
Transport::read / write  <===  WifiTransport plugs in HERE  ===>
    |
    v
USB AOAP bulk endpoints (today)   |   TCP socket (proposed)
```

### Protocol details

- **Framing:** Custom length-prefixed frames with fragmentation support. Error string:
  `"Framing error: len=%lu framelen=%d"`. Flags: `FRAG_FIRST` (start of message
  with `message_size`), `FRAG_MORE` (continuation fragment).
- **Security:** TLS with mutual authentication (client cert + root cert + private key).
  Error: `"Shutting down connection due to authentication failure"`.
- **Service discovery:** `ServiceDiscoveryRequest` / `ServiceDiscoveryResponse` protobuf.
- **Channels:** `ChannelOpenRequest` / `ChannelOpenResponse`,
  `ChannelCloseNotification`. Channel 0 (type 0x80) is the control channel.
- **No fixed TCP ports in the receiver library** — it is fully transport-agnostic
  (operates on a byte stream). The well-known wireless AA ports (5280 for discovery,
  6000/6001 for media) are for the phone side, not baked into `libaauto-receiver.so`.

---

## GalReceiverTransportStatus enum

The `notifyStatus` method reports connection state changes. The status values are
integers in the range **0x190 to 0x19D (decimal 400 to 413)**, giving 14 possible
values.

Evidence from disassembly (`notifyStatus` switch statement):
```
status - 0x190 <= 0xD    // range check: 14 values
```

Observed immediates in the binary: `0x190` (400), `0x192` (402), `0x19A` (410),
`0x19C` (412).

Default case logs: `"Notified unknown status/error (%d)."`

Emulation confirmed all 14 values are accepted without crashing.

Exact symbolic names for each value are not yet recovered (need Ghidra enum analysis
or live DLT log capture).

---

## Critical finding: GalReceiver has no public constructor

Emulation testing on x86_64 Linux (AlmaLinux 10, glibc 2.39) revealed that
`GalReceiver` **cannot be constructed outside of `androidauto_ps`**:

```
Evidence:
  GalReceiver::GalReceiver() C1 = nil    (no public constructor symbol)
  GalReceiver::GalReceiver() C2 = nil

  calloc(sizeof(GalReceiver)) + init() --> segfault
  Reason: internal C++ members (std::mutex, std::deque, shared_ptr)
          are not constructed by calloc, only zeroed
  init() assumes a properly-constructed object and crashes on
          null shared_ptr refcounts in ChannelManager subobject
```

`androidauto_ps` constructs `GalReceiver` internally using placement-new or a
friend factory. The constructor is not exported.

**What this means for the implementation:** A standalone daemon cannot create its own
`GalReceiver`. The `WifiTransport` **must run inside `androidauto_ps`** via
`LD_PRELOAD` (a Linux mechanism that injects a shared library into a running
process). This is not a problem — it's actually the cleaner approach, because:

1. We share the existing `GalReceiver` instance (already properly constructed)
2. All endpoints (video, audio, touch) are already registered
3. TLS certificates are already loaded
4. The HMI integration (`_State` on `/dev/service_bus`) already works

We only replace step 6 of the startup sequence: swap `AoapTransport` for
`WifiTransport` and skip the USB device switch.

---

## Implementation approach

The daemon is delivered as a shared library (`libaauto-wifi-transport.so`) that:

1. Is loaded into `androidauto_ps` via `LD_PRELOAD`
2. Hooks the `startAoap` entry point (`CAndroidautoAccessorAauto::startAoap` @ `0x646e50`)
3. When no USB device is present, intercepts at step 6:
   - Skips `AoapDevice::switchDevice`
   - Creates `WifiTransport(galReceiver, sockfd)` instead of `AoapTransport`
4. Calls inherited `Transport::start()` then `GalReceiver::start()`
5. Publishes `_State(ConnectionState=connected)` on `/dev/service_bus` so the HMI
   switches to the Android Auto view

A separate orchestrator process (or thread within the library) manages:
- Starting/stopping `hostapd` and DHCP
- Bluetooth AA profile advertisement and RFCOMM handshake
- mDNS `_androidcar._tcp` registration
- TCP accept (waiting for the phone to connect over Wi-Fi)
- Passing the accepted socket fd to `WifiTransport`
- Yielding to wired AA when a USB cable is detected (USB uevent monitoring)
