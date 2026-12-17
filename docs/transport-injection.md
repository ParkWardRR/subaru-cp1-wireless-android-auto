# Transport Injection: How to Replace USB with Wi-Fi

This is the core technical mechanism for adding wireless Android Auto to the CP1.
The head unit's Android Auto binary (`androidauto_ps`) uses a C++ class called
`Transport` to read and write bytes to your phone. Today, the only implementation
of `Transport` is `AoapTransport`, which talks over USB. We write a new
`WifiTransport` that talks over a TCP socket instead.

Everything in this document comes from static analysis and Ghidra decompilation of
firmware `Version13(RC2304)_F31BMM151-680`. Binaries analyzed:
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

**How bytes flow from `read()` to `GalReceiver`:** `GalReaderThread::run` @
`0x36765699f0` calls `readOrFail(transport, buf, 4)` to get the 4-byte frame header,
then `getAdditionalBytesToRead(header)` to learn the payload length, then
`readOrFail(buf+4, payloadLen)` to get the payload, and finally
`GalReceiver::queueIncoming(IoBuffer)`. `readOrFail` loops on virtual `read`
(vtable `+0x18`) until the buffer is full (−1 = fatal → stop, −2 = retry).

The Transport does **not** call `queueIncoming` itself — that's handled by the
reader thread, which is a member of the Transport object.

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

## The connection sequence: what happens when a phone connects

When a USB phone is plugged in, `androidauto_ps` runs this sequence (recovered by
Ghidra decompilation of `androidauto_ps`; log labels in
`CAndroidautoAccessorAauto.cpp` number the steps):

```
Step  What happens                                    Wi-Fi change?
----  ----------------------------------------------- ----------------
 1.   CAndroidautoAccessorAauto::SwitchDevice         SKIP (nothing to switch)
        |-- startAoap @ 0x646e50: build aoapTransportInfo
        |     ("Android" / "Android Auto" / "http://www.bosch.com" /
        |      "1234567890" + vendorId/productId/serial)
        |-- AoapDevice::switchDevice(dev, info, out)   [10 s timeout]  <-- interpose
 2.   CAndroidautoAccessorAauto::StartConnection @ 0x654910
        |-- operator_new(0x140) -> Session::Session @ 0x652780
        |     GalReceiver constructed INLINE here: operator_new(0x1ac0),
        |     Mutex/Semaphore/SslWrapper/string member ctors,
        |     shared_ptr member at Session +0xa0 (refcount) / +0xa8 (ptr)
        |-- Session::StartConnection @ 0x6544d0  ("Step 3" in its own logs)
              |-- InitGALReciver @ 0x650210
              |     GalReceiver::init(callbacks)   [ChannelManager::init,
              |       MessageRouter::init, setupMapping(0,0)]
              |     AuthenticatorSetup (Google PEMs -> SslWrapper::init)
              |     setIdentityInfo("SUBARU") / setHeadUnitInfo("DENSO")
              |     setSessionConfiguration (Base vs High/Middle UI flags)
              |-- 11 endpoint setups:
              |     VideoSink, InputSource, AudioSinkMedia, AudioSinkGuidance,
              |     AudioSource, SensorSource, BluetoothEndpoint, PhoneStatus,
              |     MediaPlaybackStatus, NavigationStatus, KeycodeSource
              |-- GalReceiver::start() -> Controller::start()   [work queue ONLY;
              |     the I/O threads do not exist yet]
 3.   operator_new(0xa8) -> AoapTransport(galReceiver, aoapInfo) @ 0x655011
        REPLACE: WifiTransport(rx, sockfd)             <-- interpose
      Transport::start(0,0,0,0)
        starts the GalReaderThread @ +0x18 and GalWriterThread @ +0x38,
        which are MEMBERS OF THE TRANSPORT (not of GalReceiver)  Same
 4.   Publish _State via ServiceFacade                 Same
        --> HMI switches to Android Auto view
```

**What changes for Wi-Fi:** the `AoapDevice::switchDevice` call (Step 1 — puts the
phone into Android Open Accessory mode over USB) is skipped, and the `AoapTransport`
constructor (Step 3) is replaced with `WifiTransport`. Everything else — including
`GalReceiver::start()` and all endpoints — runs exactly as before. Note the ordering:
`GalReceiver::start()` runs *before* the transport exists, and the reader/writer
threads live in the transport and are started by `Transport::start`.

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

- **Framing:** Custom length-prefixed frames (recovered statically by Ghidra,
  2026-12-16 — no capture needed):

  ```
  byte 0      channel id (0 = control channel; 256-entry table at GalReceiver+0x900)
  byte 1      flags
                bits 0-1 (0x03) FragInfo: 0=FRAG_MORE, 1=FRAG_FIRST,
                                 2=FRAG_LAST, 3=FRAG_SINGLE (whole message)
                bit 2   (0x04) control frame -> ChannelManager::handleChannelControl
                                 (set for ChannelOpenResponse / ChannelCloseNotification)
                bit 3   (0x08) payload is TLS ciphertext (SslWrapper pipeline);
                                 REQUIRED for channel != 0
                bits 4-7      unused in this build
  bytes 2-3   payload length, big-endian uint16
  [bytes 4-7] total message size, big-endian uint32, PRESENT ONLY for FragInfo==1
  payload     `length` bytes (max 0x3F00 = 16128 per frame; messages >= 0x3F01
              are split FIRST/MORE.../LAST)
  ```

  Error strings: `"Framing error: len=%lu framelen=%d"` (decodeFrame, exact-length
  check), `"Framing error: expected FRAG_FIRST->message_size=%d, received=%d"`
  (framesToMessage), `"Bad payload length %d. Shutting down due to potential
  framing error."` (reader thread). Encoder/decoder:
  `ChannelManager::encodeFrame` @ `0x367655e620` / `decodeFrame` @ `0x367655e7b0`;
  reader loop `GalReaderThread::run` @ `0x36765699f0` (read 4 header bytes →
  `getAdditionalBytesToRead` → read payload → `queueIncoming`).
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

Evidence from disassembly (`notifyStatus` switch statement @ `0x3676569730`):
```
status - 0x190 <= 0xD    // range check: 14 values, then a default case
```

**Semantics recovered by Ghidra (2026-12-16)** — two independent channels, each with
an "OK" seed value (the `AoapTransport` ctor sets `+0x74 = 400`, `+0x7c = 410`):

| value | name (best supported) | behaviour in `notifyStatus` | emitted by |
|---|---|---|---|
| 400 | write OK | set write-state, reset throttle, notify (dedup) | `validateTransfer(result==0, write)` |
| 401 | write error | set write-state, notify | `validateTransfer(other err, write)` |
| 402 | write I/O error | set write-state, notify **rate-limited** (1 per 10 calls) | `validateTransfer(-1, write)` |
| 403 | write timeout | set write-state, notify | `validateTransfer(-7, write)` |
| 404-409 | *not handled* | `default` → logs `"Notified unknown status/error (%d)."` and notifies the listener with **420 (0x1a4)** | never |
| 410 | read OK | set read-state, reset throttle, notify (dedup) | `validateTransfer(result==0, read)` **and** `validateTransfer(-7, read)` (read timeout is treated as benign) |
| 411 | read error | set read-state, notify | `validateTransfer(other err, read)` |
| 412 | read I/O error | set read-state, notify **rate-limited** (1 per 10) | `validateTransfer(-1, read)` |
| 413 | read timeout (inferred) | set read-state, notify | never emitted by this firmware |

* Only caller in the entire firmware is `AoapTransport::validateTransfer(int, bool)`
  @ `0x36752022c0` (`libaauto-receiver.so` has **zero** internal call sites); its DLT
  strings name the cases (`"I/O error (%d) occurred during read"`, `"Timeout (%d)
  occurred during write"`, …).
* The enum reaches **at least 420** (the default branch forwards unknowns as 0x1a4).
* Emulation confirmed all 14 values are accepted without crashing.
* **Exact symbolic spellings still not recovered** — and no longer expected to be:
  there is no `GalReceiverTransportStatus_Name` / name table / string in
  `androidauto_ps`, `libaauto-receiver.so`, `libaauto-aoap-transport.so`,
  `libaauto-fs-auth.so` or `libaauto-developers-auth.so`. Only a live DLT capture of a
  real session (`aauto_transport` context) or Google's GAL SDK headers can confirm the
  spellings; the semantics above are sufficient to implement against.

Full write-up: `nbt-evo-toolkit/research_notes/subaru-aa-ghidra/ANALYSIS.md` (§2).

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

**Ghidra pass (2026-12-16) — how it is actually constructed:** neither placement-new
nor a friend factory. The default constructor is *fully inlined into `androidauto_ps`*,
inside `Session::Session` @ `0x652780` (source
`…/androidautoservice/accessor/src/CAndroidautoAccessorAauto.cpp`):

```c
local = operator_new(0x1ac0);              // sizeof(GalReceiver) == 6848
// zero-fill 256-entry channel table  +0x900..+0x1900
Mutex::Mutex(+0x1910); Semaphore::Semaphore(+0x1938); SslWrapper::SslWrapper(+0x1aa0);
// std::string SSOs +0x1988..+0x1a68, secondary-base vptr +0x1968
// stored as shared_ptr member: Session+0xa0 = refcount(4 bytes), +0xa8 = GalReceiver*
```

The destructor is inlined in the same translation unit (weak
`shared_ptr<GalReceiver>::putRef` @ `0x54bff0`, 3 sites) — which is why no
`GalReceiver` constructor/destructor symbol exists in *any* binary and a harness
`dlsym` returns nil. Ownership: `CAndroidautoAccessorAauto::StartConnection` @
`0x654910` allocates the `Session` (`operator_new(0x140)`), which constructs the
receiver, then runs `Session::StartConnection` (init + endpoints +
`GalReceiver::start()`), and only then allocates the `AoapTransport`
(`operator_new(0xa8)` @ `0x655011`) and calls `Transport::start(0,0,0,0)`.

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
2. Interposes the **imported dynamic symbols** (these are what a preload can actually
   replace — `GalReceiver` itself has no symbol to interpose):
   - `adit::aauto::AoapDevice::switchDevice(...)` — called by `startAoap` @
     `0x646e50`; return 0 to skip the USB AOA switch (Step 1 passes without a phone
     on USB)
   - `adit::aauto::AoapTransport::AoapTransport(shared_ptr<GalReceiver>,
     aoapTransportInfo_t*)` — called at `0x655011` (PLT `0x512f30` → GOT `0x98eed8`).
     **This is the hook point**: it receives the already-constructed GalReceiver as
     its second argument, and its stock body does *no* USB work (verified: it only
     copies the shared_ptr, sets the vptr, constructs the embedded
     `GalReaderThread` @ +0x18 / `GalWriterThread` @ +0x38, clears the stop flag and
     seeds status states 400/410).
3. Recommended construction trick: `dlopen` the real `libaauto-aoap-transport.so`,
   `dlsym` and **call the original constructor** (correct base layout + embedded
   threads for free), then overwrite the vptr at `+0` with your `WifiTransport`
   vtable (5 slots: `~dtor`, `~dtor(delete)`, `abortReads`, `read`, `write`).
   The allocation size `0xa8` is baked into `androidauto_ps`, so keep the socket fd
   in a side table keyed by `this`.
4. Let the stock code run the rest: `Transport::start(0,0,0,0)` starts the embedded
   reader/writer threads (do **not** call `GalReceiver::start()` yourself — it already
   ran inside `Session::StartConnection`, *before* the transport existed, and only
   starts the work queue)
5. Publishes `_State(ConnectionState=connected)` on `/dev/service_bus` so the HMI
   switches to the Android Auto view

A separate orchestrator process (or thread within the library) manages:
- Starting/stopping `hostapd` and DHCP
- Bluetooth AA profile advertisement and RFCOMM handshake
- mDNS `_androidcar._tcp` registration
- TCP accept (waiting for the phone to connect over Wi-Fi)
- Passing the accepted socket fd to `WifiTransport`
- Yielding to wired AA when a USB cable is detected (USB uevent monitoring)
