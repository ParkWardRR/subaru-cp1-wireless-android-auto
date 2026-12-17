# Emulation Results

We ran the head unit's firmware libraries on a regular x86_64 Linux PC to test
the Android Auto internals without needing the actual hardware. This page documents
what worked, what didn't, and why the results matter.

---

## Test environment

| | Detail |
|-|--------|
| **Host** | zagato.alpina — x86_64 AlmaLinux 10 |
| **glibc** | 2.39 (backward-compatible with firmware's GLIBC_2.4/2.12/2.14) |
| **Compiler** | gcc 14.4, g++ |
| **Harness** | `fake_transport_harness.cpp` linking firmware `.so` files directly |

### Firmware libraries loaded

| Library | Size | Purpose |
|---------|------|---------|
| `libaauto-receiver.so` | 1.9 MB | Google AA protocol layer (GalReceiver, SslWrapper, MessageRouter) |
| `libaauto-developers-auth.so` | 12 KB | Embedded Google TLS certificates |
| `libaauto-aoap-transport.so` | 27 KB | Transport base class (vtable definition) |
| `libssl.so.1.0.2` | — | OpenSSL (extracted from firmware's `lib64/`) |
| `libcrypto.so.1.0.2` | — | OpenSSL crypto (extracted from firmware's `lib64/`) |
| `libprotobuf.so.10` | — | Google Protocol Buffers (extracted from firmware's `lib64/`) |
| `libdlt.so` | — | DLT logging (extracted from firmware's `lib64/`) |
| `libaoap.so` | 119 KB | AOAP library (dependency) |

All these libraries are x86_64 ELF shared objects — they run natively on any
x86_64 Linux system with a compatible glibc. The firmware's glibc requirements
(2.4, 2.12, 2.14) are far below our host's 2.39.

---

## Results

### Test 1: Symbol resolution — CONFIRMED

All critical function symbols resolve when the libraries are loaded:

```
GalReceiver::init          = 0x36764c9a00
GalReceiver::start         = 0x36764c97c0
GalReceiver::queueIncoming = 0x36764c9810
Transport::notifyStatus    = 0x3676569730
SslWrapper::init           = 0x36764c3800
```

This confirms the static reverse engineering was correct — the functions exist at the
expected addresses with the expected signatures.

### Test 2: TLS certificate loading — CONFIRMED

```
SslWrapper::init(root=1284, client=1146, key=1703) SUCCESS (exit 0)
```

We called `SslWrapper::init()` with the three PEM strings extracted from
`libaauto-developers-auth.so`:
- Root certificate: 1284 bytes (Google Automotive Link, self-signed, valid 2014–2044)
- Client certificate: 1146 bytes (Google-Linux-Reference, signed by root)
- Private key: 1703 bytes (RSA, matches client cert)

The function accepted all three and returned success. This confirms:
- The embedded Google certificates are valid and usable
- TLS operates at the GalReceiver layer, **above** the Transport layer
- A Wi-Fi Transport only carries encrypted bytes — no certificate handling needed
  in the Transport itself

### Test 3: notifyStatus enum — CONFIRMED

```
notifyStatus(0x190..0x19D) — all 14 values OK (exit 0)
```

We called `Transport::notifyStatus()` with every value from 0x190 (400) through
0x19D (413). All 14 values were accepted without crashing. The function uses a
switch statement internally: `status - 0x190 <= 0xD`.

The exact *spellings* of each status code are still unknown — and the Ghidra pass
(2026-12-16) showed why: no name table exists in any binary. But the **semantics**
are recovered: 400–403 are the write channel and 410–413 the read channel, each
carrying OK / error / I-O-error (rate-limited) / timeout; 404–409 hit the default
case (logged as unknown) and are forwarded to the listener as 420. The only caller
in the firmware is `AoapTransport::validateTransfer`, whose DLT strings name the
cases. See `nbt-evo-toolkit/research_notes/subaru-aa-ghidra/ANALYSIS.md` §2.

### Test 4: GalReceiver standalone construction — BLOCKED

```
GalReceiver::init returned 1        (failure)
queueIncoming(1 byte) → SIGSEGV    (segmentation fault)
GalReceiver::start()   → SIGSEGV
GalReceiver::GalReceiver() C1=nil C2=nil   (no public constructor)
```

We tried to create a GalReceiver by allocating memory (`calloc`) and calling `init()`.
It didn't work. Here's why:

**GalReceiver has no public constructor.** The symbol `GalReceiver::GalReceiver()`
is nil in the library's symbol table. The class has C++ members that need proper
construction — `std::mutex`, `std::deque`, `std::shared_ptr` — and `calloc` just
gives you zeroed memory, which is not the same as a constructed object.

**`init()` returns 1 (failure)** because `ChannelManager::init` tries to access
fields at offset +0x1000 on its subobject, which are `shared_ptr` refcounts that
are null in zeroed memory, causing early-exit paths.

**`queueIncoming` and `start` crash** because they try to lock mutexes that were
never constructed.

In the real head unit, `androidauto_ps` constructs GalReceiver internally — and the
Ghidra pass (2026-12-16) pinned down exactly how: **the default constructor is fully
inlined into `Session::Session` @ `0x652780`** (`operator_new(0x1ac0)` + member
ctors; `shared_ptr` member at Session +0xa0/+0xa8; the destructor is inlined there
too, as the weak `shared_ptr<GalReceiver>::putRef` @ `0x54bff0` shows). It is
*neither* placement-new *nor* a friend factory — there is simply no constructor
symbol in any binary to call or interpose.

---

## What this means for the implementation

The GalReceiver construction blocker is actually good news for our approach:

**It confirms that our daemon must run inside `androidauto_ps`, not as a separate
process.** We can't build GalReceiver from scratch, so we hook into the existing
one that `androidauto_ps` has already created.

This is done via `LD_PRELOAD`: we write a shared library (`libaauto-wifi-transport.so`)
that gets loaded into `androidauto_ps` at startup. When the process constructs its
GalReceiver and calls `startAoap`, our library intercepts the transport creation step
and swaps in a Wi-Fi transport instead of the USB transport. The GalReceiver is
already properly constructed — we just change how it gets its data.

---

## Emulation approaches compared

We evaluated four ways to test firmware code without the actual head unit:

| Approach | Difficulty | What it answers |
|----------|-----------|-----------------|
| **Full-system QEMU** (boot the entire Linux image in a VM) | Hard — needs virtio, i915/GVT GPU passthrough, `service_bus.ko` kernel module, CSR Wi-Fi drivers | Boot logs, service startup order |
| **Chroot/container** (run services from extracted rootfs) | Medium — services start but hardware-dependent ones fail (GPU, Wi-Fi, service_bus) | Service configs, DLT logging, IPC if mocked |
| **Unit-level harness** (link individual `.so` files and call functions) | Easy — just need x86_64 Linux with compatible glibc | Transport API, TLS loading, protocol framing, `queueIncoming` flow |
| **Live unit** (SSH or serial into real hardware) | Blocked on hardware | Everything |

We used the **unit-level harness** approach. It answered the most critical questions
(TLS works, status enum is valid, symbols match our RE) and revealed the GalReceiver
construction constraint — all without needing hardware.

---

## What still needs a live unit

| Question | Why we can't emulate it |
|----------|------------------------|
| AP+STA Wi-Fi concurrency (`iw list`) | Needs the actual CSR radio hardware |
| Real phone-to-head-unit TLS handshake | Needs a phone and working Wi-Fi AP |
| mDNS/Bluetooth pairing flow | Needs Bluetooth hardware |
| HMI rendering of the AA view | Needs GPU and Weston compositor |
| `notifyStatus` enum **spellings** | No name table exists in any binary (Ghidra pass confirmed) — only a live DLT capture or Google's GAL SDK headers can give Google's exact names; the *semantics* (write 400–403 / read 410–413 = OK/error/I-O-error/timeout, 404–409 unknown → 420) are recovered — see `nbt-evo-toolkit/research_notes/subaru-aa-ghidra/ANALYSIS.md` §2 |
| ~~AA frame capture from a wired session~~ | **No longer needed** — the frame format was recovered statically (4-byte header `[channel][flags][len_be16]` + optional `message_size_be32` for FRAG_FIRST; flags: FragInfo 0=MORE/1=FIRST/2=LAST/3=SINGLE, bit2=control, bit3=TLS; max 0x3F00/frame) |
