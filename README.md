# Wireless Android Auto for Subaru Gen 4 (CP1)

Adding wireless Android Auto to the 2020–2022 Subaru Legacy, Outback, WRX, and BRZ
head units — using the hardware that's already inside them.

These cars have a Denso "Gen 4 CP1" head unit with an 11.6-inch touchscreen.
They support **wired** Android Auto and **wireless** CarPlay, but **not wireless
Android Auto**. The Wi-Fi radio, Bluetooth stack, access-point software, and mDNS
daemon are all there — Subaru just never wrote the Android Auto side.

---

## What's left to build

### Before writing code

1. **A bench CP1 head unit** — 2020–2022 Outback or Legacy, part number prefix
   `86201AN`. Used units on eBay for $200–400. Needed for live testing (don't
   experiment on your car's unit).

2. **`iw list` output from a live unit** — answers whether the Wi-Fi chip can run
   a hotspot and stay connected to another network at the same time. One command,
   once you have shell access.

### Implementation

3. **`libaauto-wifi-transport.so`** — C++ shared library loaded via `LD_PRELOAD`
   into `androidauto_ps`. Interposes two PLT imports:
   - `AoapDevice::switchDevice` → return 0 (skip USB switch)
   - `AoapTransport::AoapTransport` at PLT `0x512f30` → call original via `dlsym`,
     then overwrite vptr with `WifiTransport` (5 virtual methods wrapping a TCP socket)

   See [docs/transport-injection.md](docs/transport-injection.md).

4. **Orchestrator daemon** — manages Bluetooth handshake, Wi-Fi hotspot lifecycle,
   mDNS `_androidcar._tcp` advertisement, and TCP accept. Adapts protocol logic from
   [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs).

5. **systemd integration** — on-demand service units (same pattern as CarPlay's
   `cplay-hostapd.service`).

---

## What's been done (newest first)

### 2026-12-16 — Ghidra static analysis of `androidauto_ps`

Decompiled the three core binaries (`androidauto_ps`, `libaauto-receiver.so`,
`libaauto-aoap-transport.so`) with Ghidra 12.2 headless. Answered every open
question from the emulation pass:

| Finding | Detail | Confidence |
|---------|--------|------------|
| **GalReceiver construction path** | Default constructor is fully inlined into `Session::Session` @ `0x652780` (`operator_new(0x1ac0)`, sizeof = 6848 bytes). Not placement-new, not a friend factory — no symbol exists in any binary. `shared_ptr` member at Session `+0xa0`/`+0xa8`; destructor also inlined (weak `putRef` @ `0x54bff0`). | High |
| **Exact interposition target** | `AoapTransport::AoapTransport(shared_ptr<GalReceiver>, aoapTransportInfo_t*)` at call site `0x655011`, PLT `0x512f30`. Stock ctor does **no USB work** — copies the `shared_ptr`, sets vptr, constructs embedded reader/writer threads, seeds status 400/410. | High |
| **Interposition recipe** | Call original ctor via `dlsym` (free base construction), overwrite vptr at `+0` with WifiTransport vtable. Object size is `0xa8` (baked into caller), so keep socket fd in a side table. | High |
| **Full call order** | `StartConnection` @ `0x654910`: (1) `Session::Session` → GalReceiver inlined, (2) `InitGALReciver` + 11 endpoints + `GalReceiver::start()`, (3) `AoapTransport` ctor, (4) `Transport::start` → I/O threads. `startAoap` @ `0x646e50` only does the USB switch. | High |
| **notifyStatus semantics** | Write channel 400–403 / read channel 410–413, each = OK / error / I/O error (rate-limited) / timeout. 404–409 hit default → logged as unknown, forwarded as 420. Only caller: `AoapTransport::validateTransfer` (DLT strings name the cases). No name table exists in any binary. | High |
| **AA frame format** | 4-byte header `[channel][flags][len_be16]` + optional `message_size_be32` for FRAG_FIRST. FragInfo: 0=MORE, 1=FIRST, 2=LAST, 3=SINGLE. Max 16128 bytes/frame (`0x3F00`). Flag bit 3 = TLS ciphertext (required for channel != 0). Encoder/decoder confirmed in `ChannelManager`. | High |
| **Thread ownership** | `GalReaderThread` and `GalWriterThread` are members of the **Transport** (at `+0x18` and `+0x38`), not of GalReceiver. Started by `Transport::start()`, which calls virtual `read`/`write` on your vptr. | High |

Full write-up: [docs/ghidra-analysis.md](docs/ghidra-analysis.md)

### 2026-12-15 — Emulation on x86_64 Linux

Ran the firmware's `libaauto-receiver.so` on a standard x86_64 Linux PC (AlmaLinux 10,
glibc 2.39) to test the AA internals without hardware:

| Test | Result |
|------|--------|
| TLS certificate loading | `SslWrapper::init(root=1284, client=1146, key=1703)` → success (exit 0) |
| Transport status enum | All 14 values (400–413) accepted without crash |
| Symbol resolution | `GalReceiver::init/start/queueIncoming`, `Transport::notifyStatus`, `SslWrapper::init` all found at expected addresses |
| GalReceiver standalone | **Blocked** — no public constructor (`GalReceiver::GalReceiver()` = nil). `calloc` + `init` → segfault. Explained by the Ghidra pass above. |

This confirmed the daemon must run inside `androidauto_ps` via `LD_PRELOAD`, not
as a separate process. Full results: [docs/emulation-results.md](docs/emulation-results.md)

### 2026-12-14 — Wireless CarPlay analysis

Mapped the entire wireless CarPlay stack from firmware to find what Android Auto can
reuse. Answer: everything except the protocol itself.

| CarPlay component (shipping, production) | Android Auto equivalent |
|------------------------------------------|------------------------|
| `cplay-hostapd.conf` (nl80211, WPA2, 2.4 GHz) | Clone, change SSID and channel |
| `cplay-dhcpd.conf` (10.0.0.0/24) | Clone, use 10.0.1.0/24 |
| `mdnsresponder` (`_airplay._tcp`) | Same daemon, also advertise `_androidcar._tcp` |
| `bluetooth.service` + MFi pairing | BlueZ AA profile + RFCOMM (no MFi needed) |
| `ConnectionService` (`ConnectProhibit*`) | Same arbiter — register as another participant |
| `carplayd` + AirPlay stack | `WifiTransport` → `GalReceiver` (already in `androidauto_ps`) |
| `carplay-smoketest -wl -autotest=90` | Build an equivalent test harness |

See [docs/why-wireless-works.md](docs/why-wireless-works.md)

### 2026-12-13 — Android Auto binary analysis

Disassembled `androidauto_ps` and its libraries. Found the transport-agnostic
architecture — `GalReceiver` consumes bytes through `queueIncoming()` and doesn't
know whether they came from USB or Wi-Fi:

```
Phone (USB or Wi-Fi)
    │
    ▼
Transport::read() / write()     ← 5 virtual methods (the only thing to replace)
    │
    ▼
GalReceiver::queueIncoming()    ← Google's protocol layer (transport-agnostic)
    │
    ▼
SslWrapper (TLS)  →  ChannelManager (framing)  →  MessageRouter (protobuf)
    │                       │                           │
    ▼                       ▼                           ▼
GStreamer              ALSA audio               Wayland touch
(H.264 → screen)      (speakers)               (input surface 5634)
```

Transport vtable (5 virtual methods — the only ones `WifiTransport` must implement):

| # | Method | WifiTransport implementation |
|---|--------|-----------------------------|
| 0 | `~Transport()` | Close TCP socket |
| 1 | `~Transport()` (deleting) | Same + `delete this` |
| 2 | `abortReads()` | `shutdown(sockfd, SHUT_RD)` |
| 3 | `read(void*, ulong)` | `recv(sockfd, buf, len, 0)` |
| 4 | `write(const void*, ulong)` | `send(sockfd, buf, len, 0)` |

TLS is handled by `SslWrapper` inside `GalReceiver` using embedded Google PEMs
(root cert 2014–2044, client cert, RSA key extracted from `libaauto-developers-auth.so`).
The Transport only carries ciphertext — no cert work needed.

See [docs/how-wired-aa-works.md](docs/how-wired-aa-works.md) and
[docs/transport-injection.md](docs/transport-injection.md)

### 2026-12-12 — Platform and firmware analysis

Unpacked firmware `Version13(RC2304)_F31BMM151-680` and mapped the platform:

| | Detail |
|---|---|
| **Platform** | QNX hypervisor → ADIT Genivi6 Linux guest (`mel-automotive-adit`, hostname `gr-mrb-64`), Intel Atom x86_64 |
| **Kernel** | 4.9.52-i915-gvt_qnx |
| **Wi-Fi/BT** | CSR 4422666C (Cambridge Silicon Radio), proprietary CSR stack, `.hcf` firmware |
| **AP mode** | Working in production — CarPlay wireless uses `hostapd` (nl80211, `hw_mode=g`, WPA2) |
| **Bluetooth** | BlueZ 5.41; `bluetoothctl`, `rfcomm`, `sdptool`, `btaudio.service` |
| **Shell access** | SSH port 5657 (`adit-service`, empty password) or serial `ttySC0` (root autologin, 115200 baud) |
| **Network** | virtio-net `172.16.21.3/24` (Linux guest), CarPlay AP on `10.0.0.0/24` |
| **Display** | Weston/Wayland + Qt 5.3; AA surface-id=5634; 1080-pixel-wide portrait |
| **Update signing** | RSA-2048 via `soft_vup` (proprietary key format); CRC32 on filesystem images |

See [docs/platform-overview.md](docs/platform-overview.md),
[docs/shell-access.md](docs/shell-access.md),
[docs/firmware-format.md](docs/firmware-format.md)

---

## How wireless Android Auto will work

```
Your phone (Wi-Fi, no cable)
    │
    ▼
WifiTransport::read() / write()      ← new code (5 methods wrapping TCP socket)
    │
    ▼
GalReceiver::queueIncoming()         ← existing Google protocol layer (unchanged)
    │
    ▼
(everything below is identical to wired AA — video, audio, touch all work)
```

The daemon:

1. **Start a Wi-Fi hotspot** — clone CarPlay's `cplay-hostapd.conf` (working in production)
2. **Bluetooth advertising** — tell nearby phones "I support wireless Android Auto"
3. **Phone connects over Bluetooth** — exchange Wi-Fi credentials (SSID and password)
4. **Phone joins the hotspot** — Bluetooth disconnects, Wi-Fi carries the stream
5. **Phone connects over TCP** — Android Auto data flows over this connection
6. **Interpose the AoapTransport constructor** — call the original (free base
   construction), overwrite vptr with WifiTransport, store socket fd in side table
7. **`Transport::start()` launches I/O threads** — they call virtual `read`/`write`
   on your vptr, feeding bytes through the existing `GalReceiver`
8. **HMI switches to Android Auto view** — `_State(ConnectionState=connected)` on
   `/dev/service_bus`

Steps 1–4 are infrastructure that already exists (CarPlay uses all of it). Step 5 is
TCP networking. Steps 6–7 are the core new code. Step 8 is a single IPC message.

---

## 2.4 GHz is not a blocker

The CP1's Wi-Fi radio is 2.4 GHz Wi-Fi 4 (802.11n). Some people think wireless
Android Auto requires 5 GHz. **It doesn't.**

| Project | Hardware | Band | Result |
|---------|----------|------|--------|
| [WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle) | Raspberry Pi Zero W | 2.4 GHz Wi-Fi 4 | **Works** — the entire project is built around it |
| [AAWireless](https://github.com/nicka101/AAWireless) adapter | 2.4 GHz mode | 2.4 GHz Wi-Fi 4 | **Works** — users report it on forums |
| [Open Headunit](https://github.com/nicka101/open-headunit) | Various | 2.4 GHz documented | **Works** — project documents 2.4 GHz support |

The limitation is throughput: 2.4 GHz caps video at 720p instead of 1080p. For a car
screen viewed at arm's length, 720p is fine.

---

## Repository structure

```
docs/
  platform-overview.md        What is the CP1? Hardware, software, architecture
  how-wired-aa-works.md       The existing Android Auto stack (from firmware analysis)
  why-wireless-works.md       CarPlay wireless proves every piece of infrastructure
  transport-injection.md      The Transport vtable, interposition recipe, and frame format
  implementation-plan.md      Step-by-step build plan
  shell-access.md             How to get a command line on the head unit
  firmware-format.md          How firmware updates are packaged and signed
  emulation-results.md        What we learned by running firmware libraries on a PC
  ghidra-analysis.md          Ghidra decompilation: construction path, call order, frame format

evidence/
  cplay-hostapd.conf          Actual CarPlay AP config extracted from firmware
  sshd-config.conf            SSH config showing empty-password access on port 5657
  serial-getty.txt            Serial console config showing root autologin
  google-aa-pems/             Extracted Google Automotive Link TLS certificates
    root-cert.pem             Self-signed root (O=Google Automotive Link, 2014–2044)
    client-cert.pem           Client cert (O=Google-Linux-Reference)
    private-key.pem           RSA private key matching the client cert

tools/
  try_ssh_adit.sh             Script to test SSH access to a CP1 unit
```

## Firmware analyzed

| Field | Value |
|-------|-------|
| Package | `Version13(RC2304)_F31BMM151-680(Mid).zip` (1.9 GB) |
| Model | F31BMM151-680 — 2021 Legacy/Outback Mid (11.6-inch, non-nav) |
| Build | RC2304, July 2023 |
| Source | [gen6firmware.com](https://www.gen6firmware.com/) |
| Unpacker | [sparkcyf/subaru-denso-tools](https://github.com/sparkcyf/subaru-denso-tools) |

## Related projects

| Project | What it is | How it relates |
|---------|------------|----------------|
| [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs) | Rust wireless AA bridge for Raspberry Pi | BT handshake + Wi-Fi protocol logic to adapt |
| [WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle) | C++ wireless AA bridge (aawgd) | Proven on 2.4 GHz Wi-Fi 4 (same as CP1) |
| [Open Headunit](https://github.com/nicka101/open-headunit) | Native AA receiver | Documents 2.4 GHz wireless AA |
| [sparkcyf/subaru-denso-tools](https://github.com/sparkcyf/subaru-denso-tools) | CP1/CP1.5 firmware unpacker | Used to extract the firmware for analysis |
| [sgayou/subaru-starlink-research](https://github.com/sgayou/subaru-starlink-research) | Gen 3 (Harman) research | Different platform, useful methodology |

## Vehicles this applies to

| Model year | Vehicle | Screen | Notes |
|------------|---------|--------|-------|
| 2020–2022 | Legacy | 11.6" | With or without navigation |
| 2020–2022 | Outback | 11.6" | With or without navigation |
| 2022–2023 | WRX | 11.6" | — |
| 2022–2023 | BRZ | 8.0" or 11.6" | Depending on trim |

The 2023+ "CP1.5" is a different generation with different firmware. This research
does not apply to it (though the methods transfer).

## Contributing

This project needs people with:
- A spare CP1 bench unit (for live testing)
- C++ experience (for the `WifiTransport` library)
- Rust experience (for adapting aa-proxy-rs)
- Ghidra / IDA experience (for remaining questions)

See [docs/implementation-plan.md](docs/implementation-plan.md) for the detailed
roadmap and what each piece involves.

## Legal

This research is performed on personally-owned hardware running personally-owned
firmware. All findings are from static analysis of firmware images. No DRM
circumvention, no proprietary protocols reimplemented, no copyrighted code
reproduced. The embedded Google TLS certificates are used only in their original
context (the head unit's own AA stack) and are documented here for research
purposes only.

## License

MIT
