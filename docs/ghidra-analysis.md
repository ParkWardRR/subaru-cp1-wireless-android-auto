# Ghidra Static Analysis Results

Decompiled the three core Android Auto binaries with Ghidra 12.2 headless
(2026-12-16) to answer every open question from the emulation pass. No
compilation, no live unit — all findings are from static decompilation of
firmware `Version13(RC2304)_F31BMM151-680`.

| Binary | Size | Ghidra project |
|--------|------|----------------|
| `androidauto_ps` | 3.7 MB | `aa` |
| `libaauto-receiver.so` | 1.9 MB | `recv` |
| `libaauto-aoap-transport.so` | 27 KB | `aoap` |

All addresses are VMAs as loaded in the ELF. The receiver and transport libraries
sit at `0x3676…` / `0x3675…` (prelinked-style vaddrs — same numbers the emulation
harness saw).

---

## 1. GalReceiver construction path

**Answer: the default constructor is fully inlined into `androidauto_ps`.**

Not placement-new, not a friend factory, and not any function you could interpose.
`GalReceiver::GalReceiver()` resolves to nil in every binary (no `.symtab`, no
`C1`/`C2` in any `.dynsym`) because the compiler inlined all the member
constructors directly into `Session::Session`.

### Evidence

`Session::Session(t_usbDeviceInformation)` @ `0x652780`
(source leaked by its own log strings:
`…/androidautoservice/accessor/src/CAndroidautoAccessorAauto.cpp`, log label `"Session"`):

```c
this[0x138] = 1;
local_60 = operator_new(0x1ac0);                     // sizeof(GalReceiver) == 6848
// zero-fill the 256-entry channel table: obj+0x900 .. obj+0x1900, stride 0x10
Mutex::Mutex((Mutex *)(local_60 + 0x1910));          // internal mutex
Semaphore::Semaphore((Semaphore *)(local_60 + 0x1938));
// std::string SSOs: +0x1988/+0x19a8/+0x19c8/+0x19e8, +0x1a08..+0x1a68
*(local_60 + 0x1968) = PTR_vtable_0098eab8 + 0x10;   // secondary base vptr
SslWrapper::SslWrapper((SslWrapper *)(local_60 + 0x1aa0));
// wrapped in a shared_ptr stored on Session:
//   this+0xa0 = refcount int*   (operator_new(4), inlined deleter)
//   this+0xa8 = GalReceiver*
… shared_ptr<GalReceiver>::putRef(...)               // weak symbol @ 0x54bff0, 3 sites
```

- `Session+0xa0/+0xa8` is the `shared_ptr<GalReceiver>`.
- `Session::InitGALReciver` @ `0x650210` reads it (`lVar5 = *(this+0xa8)`) and pokes
  the receiver directly: `+0x1988..+0x19e8` = `setIdentityInfo("sysT","SUBARU",…)`,
  `+0x1a08..+0x1a68` = `setHeadUnitInfo(…,"DENSO",…)`, `+0x1a88` driver position,
  `+0x1ab0/+0x1ab8` certificate-verification time, `+0x1a8c` session config
  (0 = Base, 7 = High/Middle `UI_CONFIG_HIDE_CLOCK|HIDE_PHONE_SIGNAL|HIDE_BATTERY_LEVEL`).
- The inlined deleter `shared_ptr<GalReceiver>::putRef` (weak, `0x54bff0`) proves
  the GalReceiver **destructor is also compiled into `androidauto_ps`** (same
  translation unit), not into `libaauto-receiver.so`.

### Who owns it, and the actual call order

`CAndroidautoAccessorAauto::StartConnection(t_usbDeviceInformation)` @ `0x654910`:

```
1. operator_new(0x140) → Session::Session(...)            // GalReceiver constructed HERE
   accessor+0x18 = session
2. Session::StartConnection @ 0x6544d0   ("Step 3" in its own logs)
     InitGALReciver  @ 0x650210  → GalReceiver::init + AuthenticatorSetup
                                 + setIdentityInfo/setHeadUnitInfo/setSessionConfiguration
     VideoSinkSetup / InputSourceSetup / AudioSinkMedia+Guidance / AudioSource /
     SensorSource / BluetoothEndpoint / PhoneStatus / MediaPlaybackStatus /
     NavigationStatus / KeycodeSourceSetup   (11 endpoint setups)
     GalReceiver::start()  → Controller::start()          // NOT the I/O threads
3. operator_new(0xa8) → AoapTransport::AoapTransport(shared_ptr<GalReceiver>, aoapInfo*)
   call site 0x655011 (PLT stub 0x512f30 → GOT 0x98eed8)
   accessor+0x128/+0x130 = that transport
4. Transport::start(0,0,0,0)                             // starts the I/O threads
```

Separately, `startAoap` @ `0x646e50` only builds `aoapTransportInfo_t`
(`"Android"` / `"Android Auto"` / `"http://www.bosch.com"` / `"1234567890"` +
vendorId/productId/serial from the USB device), calls
`AoapDevice::switchDevice(dev, info, out)` (10 s timeout), and returns
`result == 0`. Its caller `SwitchDevice` @ `0x647260` is logged as "Step 1".

### What this means for the LD_PRELOAD hook

- **You cannot interpose a GalReceiver constructor — there is none, and you
  don't need one.** The receiver is constructed (and destroyed) entirely inside
  `androidauto_ps`, long before any transport exists.
- The interposable seams are the **imported dynamic symbols** `androidauto_ps`
  imports through the PLT/GOT:

  | Symbol | Called from | Hook effect |
  |--------|------------|-------------|
  | `AoapDevice::switchDevice(...)` | `startAoap` @ 0x646e50 | return 0 → skip the USB AOA switch |
  | `AoapTransport::AoapTransport(shared_ptr<GalReceiver>, aoapTransportInfo_t*)` | 0x655011 via PLT 0x512f30 | **the** hook point — receives the live `shared_ptr<GalReceiver>` in RSI |

- The stock `AoapTransport` constructor does **no USB/libusb work** (verified in
  decompiled output): it copies the `shared_ptr` into `+0x08/+0x10`, sets the vptr,
  constructs the embedded `GalReaderThread` @ `+0x18` and `GalWriterThread` @ `+0x38`,
  clears `+0x58` (stop flag), and seeds the status states `+0x74 = 400`, `+0x7c = 410`.

**The clean recipe:**

1. `LD_PRELOAD` interposes `AoapTransport::AoapTransport`
2. `dlopen("libaauto-aoap-transport.so")` + `dlsym` the original and **call it**
   (you get a fully constructed `Transport` base — embedded threads included — for free)
3. Overwrite the vptr at `+0` with your `WifiTransport` vtable
   (5 slots: `~dtor`, `~dtor(delete)`, `abortReads`, `read`, `write`)
4. Keep the socket fd in a side table keyed by `this`: the allocation size is baked
   into `androidauto_ps` as `operator_new(0xa8)`, so you cannot grow the object

**Ordering:** `GalReceiver::start()` runs **before** the transport exists (step 2
before step 3) and only starts the work queue (`Controller::start()`). The
GalReader/GalWriter threads are **members of the Transport** and are started by
`Transport::start(int,int,int,int)`. Your substitute must let the stock
`Transport::start` run.

---

## 2. `notifyStatus` enum — semantics recovered for 8 of 14

`Transport::notifyStatus(GalReceiverTransportStatus)` @ `0x3676569730`:

| Value | Name (best supported) | Behaviour | Emitted by |
|-------|----------------------|-----------|------------|
| 400 | write OK | set write-state `+0x74=400`, reset throttle `+0x70=0`, notify (dedup) | `validateTransfer(0, write)` |
| 401 | write error | set `+0x74`, notify | `validateTransfer(other, write)` |
| 402 | write I/O error | set `+0x74`, notify **rate-limited** (1 per 10 calls) | `validateTransfer(-1, write)` |
| 403 | write timeout | set `+0x74`, notify | `validateTransfer(-7, write)` |
| 404–409 | *not handled* | `default` → logs `"Notified unknown status/error (%d)."`, notifies listener with **420** | never |
| 410 | read OK | set read-state `+0x7c=410`, reset throttle `+0x78=0`, notify (dedup) | `validateTransfer(0, read)` **and** `validateTransfer(-7, read)` (read timeout treated as benign) |
| 411 | read error | set `+0x7c`, notify | `validateTransfer(other, read)` |
| 412 | read I/O error | set `+0x7c`, notify **rate-limited** (1 per 10) | `validateTransfer(-1, read)` |
| 413 | read timeout (inferred) | set `+0x7c`, notify | never emitted by this firmware |

**Two independent channels.** 400–403 maintain `Transport+0x70/+0x74` (write side),
410–413 maintain `+0x78/+0x7c` (read side). The `AoapTransport` ctor seeds them
with 400 / 410 (OK is the idle state on both sides).

**Only caller in the entire firmware:** `AoapTransport::validateTransfer(int, bool)`
@ `0x36752022c0`. Zero call sites inside `libaauto-receiver.so` itself. Its DLT strings
name the semantics: `"I/O error (%d) occurred during write"`,
`"Timeout (%d) occurred during write"`, etc.

**413 is handled but never emitted.** Read-timeout is reported as 410 (benign). The
name "read timeout" for 413 is inferred from the grouping (411/413 share the
read-state field exactly as 401/403 share the write-state field) — medium confidence.

**No name table exists.** No `GalReceiverTransportStatus_Name`, no descriptor function,
no matching string in any binary. Only a live DLT capture (`aauto_transport` context) or
Google's GAL SDK headers can confirm the exact spellings. The semantics above are
sufficient to implement against.

**For the WifiTransport:** report 400/410 after a successful `write`/`read`, 402/412
on `EIO`, 403/413 on timeout, 401/411 on other errors — the base class handles
throttling, dedup, and normalization.

---

## 3. AA frame format — fully recovered statically

The framing code is all inside `libaauto-receiver.so` (ChannelManager + the two
transport threads). The Transport never sees frames — it just reads and writes raw
byte streams.

### Wire layout

```
byte 0        channel id (0 = control channel; 256-entry table at GalReceiver+0x900)
byte 1        flags
                bits 0-1 (0x03): FragInfo   (see table)
                bit     2 (0x04): control frame → ChannelManager::handleChannelControl
                                   (set for ChannelOpenResponse / ChannelCloseNotification)
                bit     3 (0x08): payload is TLS ciphertext (SslWrapper pipeline)
                bits 4-7        : unused (never read or written in this build)
bytes 2-3     payload length, big-endian uint16
[bytes 4-7]   total message size, big-endian uint32 — PRESENT ONLY when FragInfo==1
              (FRAG_FIRST); payload starts at offset 8, otherwise at offset 4
payload       `length` bytes; if flag 0x08 set → TLS ciphertext, decrypted in place
```

`FragInfo` values (protobuf enum, `FragInfo_IsValid(int)` @ `0x36764eb880` →
`return value < 4`):

| Value | Name | When used |
|-------|------|-----------|
| 0 | FRAG_MORE | Middle fragment |
| 1 | FRAG_FIRST | First frame when message >= 16129 bytes; carries `message_size` in bytes 4–7 |
| 2 | FRAG_LAST | Last fragment |
| 3 | FRAG_SINGLE | Whole message fits in one frame (< 16129 bytes); no `message_size` field |

Max payload per frame: **16128 bytes** (`0x3F00`). Messages of 16129 bytes or more are
split FIRST / MORE… / LAST.

### Validation (confirmed in code)

- `ChannelManager::getAdditionalBytesToRead(header)` @ `0x367655e790`:
  `bswap16(header[2..3])`, then `+4` if `(header[1] & 3) == 1` (FRAG_FIRST has the
  extra 4-byte message_size).
- `ChannelManager::checkFragment` @ `0x367655f360`: rejects frames that break the
  FIRST → MORE… → LAST sequence. Rejects any frame with flag 0x08 clear on
  channel != 0 (channel 0 is the only channel allowed in plaintext).
- `ChannelManager::framesToMessage` @ `0x3676561c80`: allocates `message_size` from
  the FIRST frame, concatenates payloads. Mismatch →
  `"Framing error: expected FRAG_FIRST->message_size=%d, received=%d"`.
- `ChannelManager::decodeFrame` @ `0x367655e7b0`: parses the header, enforces
  `buffer_end == payload + length` (`"Framing error: len=%lu framelen=%d"` → −251).

### Thread loops (what the transport must sustain)

- **Read** — `GalReaderThread::run` @ `0x36765699f0`:
  `readOrFail(transport, buf, 4)` → `getAdditionalBytesToRead(header)` (≤ 0 →
  `"Bad payload length %d. Shutting down due to potential framing error."` +
  `unrecoverableError`) → `allocateBuffer` → copy 4 header bytes →
  `readOrFail(buf+4, payloadLen)` → `GalReceiver::queueIncoming(IoBuffer)`.
  `readOrFail` loops on virtual `read` (vtable `+0x18`) until full (−1 = fatal, −2 = retry).

- **Write** — `GalWriterThread::run` @ `0x3676569d00`:
  `GalReceiver::getEncodedFrame(IoBuffer*)` →
  `ChannelManager::extractEncodedFrame` → `encodeFrame` (writes the 4-byte header,
  the optional `message_size`, encrypts if flag 0x08) →
  `Transport::writeOrFail(buf, len)` → virtual `write` (vtable `+0x20`).

### What this means for the Wi-Fi path

The Wi-Fi transport carries **exactly this byte stream**. TLS is terminated by
`SslWrapper` inside `GalReceiver`, not by the transport. Your TCP socket just
shuttles bytes — ciphertext after the TLS handshake completes, plaintext channel-0
control frames before it. No capture was required to determine this; a live capture
would only be a cross-check.

---

## Open items

1. Google's **authoritative spellings** for the 14 enum values — no name table in any
   binary; needs a live DLT capture or Google's GAL SDK headers.
2. Whether the `Transport` status listener (`+0x60/+0x68`) is ever subscribed to
   in this firmware (no writer found).
3. Flag bits 4–7 of byte 1: reserved/unused in this build.
4. `notifyStatus(413)`: never emitted by this firmware (name inferred only).
