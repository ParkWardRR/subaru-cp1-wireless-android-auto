# Wireless Android Auto for Subaru Gen 4 (CP1)

Adding wireless Android Auto to the 2020–2023 Subaru Legacy, Outback, WRX, and BRZ head units.

These cars have a Denso "Gen 4 CP1" head unit with an 11.6-inch touchscreen.
They support **wired** Android Auto (plug in a USB cable) and **wireless** CarPlay
(connects over Wi-Fi, no cable needed), but **not wireless Android Auto**.

This project proves that wireless Android Auto is technically possible on this
hardware — and documents exactly how to build it.

## Why this is possible

The CP1 head unit already runs wireless CarPlay in production. That means the
Wi-Fi radio can act as an access point (a mini Wi-Fi hotspot), the Bluetooth
can do pairing handshakes, and the software stack supports wireless phone
projection. The hardware is not the problem — Subaru just never wrote the
Android Auto side.

Here is the proof, extracted directly from the head unit's firmware:

| What we checked | What the firmware shows |
|-----------------|------------------------|
| **Wi-Fi radio** | CSR 4422666C chip. Runs `hostapd` (access point software) in production for CarPlay. Config file: `cplay-hostapd.conf`, WPA2, 2.4 GHz, channel 6. |
| **Bluetooth** | BlueZ 5.41 stack. `bluetoothctl`, `rfcomm`, `sdptool` all present. Used for CarPlay pairing already. |
| **Android Auto binary** | `androidauto_ps` (3.7 MB) exists and handles wired AA. It's USB-only — zero wireless code. But the protocol layer inside (`GalReceiver`) is **transport-agnostic**: it doesn't care if bytes come from USB or Wi-Fi. |
| **mDNS** | `mdnsresponder` already running (serves CarPlay's `_airplay._tcp`). Can also serve Android Auto's `_androidcar._tcp`. |
| **Operating system** | Linux (ADIT Genivi6, kernel 4.9.52) running as a guest under a QNX hypervisor. Standard Linux tools, `systemd`, GStreamer, ALSA, Wayland. |
| **Shell access** | SSH on port 5657 (`adit-service` user, empty password) or serial console (root autologin at 115200 baud). |

---

## Roadmap

| Phase | Status | What |
|-------|--------|------|
| **1. Understand the system** | **Done** | Firmware analysis, Ghidra decompilation, emulation testing. Every question answered except one. |
| **2. Get on a live unit** | Not started | Get a spare CP1, get a shell, run `iw list` (the one remaining question). |
| **3. Wi-Fi Transport library** | Code written | ~200 lines of C++. Replace the 5 USB I/O methods with TCP socket equivalents. Needs live-unit symbol verification. |
| **4. Orchestrator daemon** | Code written | Bluetooth handshake, Wi-Fi hotspot, mDNS, TCP accept. Adapted from [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs). Needs live-unit testing. |
| **5. Integration** | Not started | systemd units, wired/wireless arbitration, power management, in-car testing. |

Full roadmap with time estimates and task breakdowns: [docs/roadmap.md](docs/roadmap.md)

### What's needed right now

1. **A bench CP1 head unit** — 2020–2022 Outback or Legacy, part number prefix
   `86201AN`. Used units available on eBay for $200–400. Needed for live testing
   (don't experiment on your car's unit).

2. **One Wi-Fi answer from a live unit** — can the Wi-Fi chip run a hotspot and
   stay connected to home Wi-Fi at the same time? Run `iw list` once you have
   shell access. Either answer works — this just determines whether AA and CarPlay
   can run wireless sessions simultaneously or take turns.

---

## What's been figured out (newest first)

### Ghidra decompilation — Dec 16

Decompiled the three core Android Auto binaries with Ghidra. This answered
every remaining question:

- **How GalReceiver is built:** The head unit's AA process constructs it
  internally — there's no way to create one from outside. This means our code
  has to run *inside* the existing AA process (via `LD_PRELOAD`, a standard
  Linux mechanism for injecting code into a running program). That's actually
  the cleaner approach — we share the existing receiver instead of rebuilding it.

- **Exactly where to hook in:** When a phone connects, the AA process creates
  a `Transport` object to talk over USB. We intercept that exact moment and
  swap in our Wi-Fi version instead. The original USB transport constructor
  does no USB-specific work (it just sets up internal threads), so we call it
  first to get a properly built base object, then replace the 5 methods that
  do I/O.

- **How the data is framed:** Messages between phone and head unit use a simple
  format — a 4-byte header (channel, flags, length) followed by the payload.
  Large messages are split into fragments. The Transport doesn't need to know
  any of this — it just reads and writes raw bytes, and `GalReceiver` handles
  the framing above it.

- **Connection status reporting:** The Transport reports "I'm OK" or "I had an
  error" using status codes (400 = write OK, 410 = read OK, etc.). We now know
  exactly which codes to report and when.

Full technical details: [docs/ghidra-analysis.md](docs/ghidra-analysis.md)

### Emulation testing — Dec 15

Ran the firmware's Android Auto libraries on a regular x86_64 Linux PC to test
them without the actual head unit:

| What we tested | Result |
|----------------|--------|
| TLS encryption setup | **Works** — the embedded Google certificates load and initialize correctly |
| Status reporting | **Works** — all 14 status codes accepted without crashing |
| Function addresses | **Match** — every function we identified statically exists where we expected |
| Building GalReceiver standalone | **Can't** — no public constructor. This is what led to the Ghidra pass above |

Full results: [docs/emulation-results.md](docs/emulation-results.md)

### Wireless CarPlay analysis — Dec 14

Mapped the entire wireless CarPlay stack to find what Android Auto can reuse.
Answer: **everything except the protocol itself.**

| What CarPlay uses (working today) | What AA needs (to build) |
|----------------------------------|--------------------------|
| `hostapd` Wi-Fi hotspot (2.4 GHz, WPA2) | Clone config, change SSID and channel |
| `dhcpd` on `10.0.0.0/24` | Clone config, use `10.0.1.0/24` |
| `mdnsresponder` for Bonjour | Same daemon, also advertise `_androidcar._tcp` |
| Bluetooth pairing via BlueZ | Same stack, different profile (AA instead of MFi) |
| `ConnectionService` Bluetooth arbiter | Same arbiter, register as another participant |

See [docs/why-wireless-works.md](docs/why-wireless-works.md)

### Android Auto binary analysis — Dec 13

Disassembled the head unit's Android Auto software and found the key insight:
**the protocol layer doesn't know or care that it's talking over USB.** It just
receives bytes. If we feed it bytes from Wi-Fi instead, everything downstream
(video, audio, touch input) works the same.

```
Your phone (USB cable today)
    │
    ▼
AoapTransport::read() / write()     ← reads/writes raw bytes over USB
    │
    ▼
GalReceiver::queueIncoming()         ← Google's protocol layer (doesn't care about USB)
    │
    ▼
SslWrapper (TLS encryption)          ← uses embedded Google certificates
    │
    ▼
ChannelManager → MessageRouter       ← splits the stream into video, audio, touch, etc.
    │               │
    ▼               ▼
GStreamer        ALSA audio
(H.264 video     (speakers)
 → screen)
```

The Transport layer has exactly **5 methods**. That's all we need to replace:

| Method | What it does | Our Wi-Fi version |
|--------|--------------|-------------------|
| destructor (×2) | Clean up | Close the TCP socket |
| `abortReads()` | Cancel a blocked read | `shutdown(sockfd, SHUT_RD)` |
| `read(buf, len)` | Get bytes from phone | `recv()` from TCP socket |
| `write(buf, len)` | Send bytes to phone | `send()` to TCP socket |

See [docs/how-wired-aa-works.md](docs/how-wired-aa-works.md) and
[docs/transport-injection.md](docs/transport-injection.md)

### Platform and firmware analysis — Dec 12

Unpacked the firmware and mapped what's inside the head unit:

| Component | Detail |
|-----------|--------|
| **CPU** | Intel Atom x86_64, running QNX hypervisor with a Linux guest VM |
| **Linux** | ADIT Genivi6, kernel 4.9.52, `systemd`, GStreamer, ALSA, Wayland |
| **Wi-Fi/BT** | CSR 4422666C chip, 2.4 GHz Wi-Fi 4, Bluetooth 4.0 (BlueZ 5.41) |
| **Display** | 11.6-inch portrait, Weston compositor, Qt 5.3 UI |
| **Shell** | SSH port 5657 (empty password) or serial console (root, no password) |
| **Updates** | RSA-2048 signed — can't install modified firmware via USB |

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
GalReceiver::queueIncoming()         ← same Google protocol layer (unchanged)
    │
    ▼
(everything below is identical to wired AA — video, audio, touch all work)
```

The daemon runs these steps:

1. **Start a Wi-Fi hotspot** — clone CarPlay's config (already works in production)
2. **Start Bluetooth advertising** — tell nearby phones "I support Android Auto wirelessly"
3. **Phone connects over Bluetooth** — exchange Wi-Fi credentials (SSID and password)
4. **Phone joins the Wi-Fi hotspot** — Bluetooth disconnects, Wi-Fi carries the stream
5. **Phone connects over TCP** — the actual Android Auto data flows over this connection
6. **Feed the TCP stream into GalReceiver** — via our `WifiTransport` class
7. **Tell the HMI "Android Auto is connected"** — the screen switches to the AA view

Steps 1–4 are infrastructure that already exists (CarPlay uses it). Step 5 is standard
TCP networking. Step 6 is the core new code (the `WifiTransport`). Step 7 is a single
IPC message on the head unit's internal bus.

## What "2.4 GHz only" means in practice

The CP1's Wi-Fi radio is 2.4 GHz Wi-Fi 4 (802.11n). Some people think wireless
Android Auto requires 5 GHz. **It doesn't.** Here's the evidence:

| Project | Hardware | Band | Result |
|---------|----------|------|--------|
| [WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle) | Raspberry Pi Zero W | 2.4 GHz Wi-Fi 4 | **Works** — the entire project is built around it |
| [AAWireless](https://github.com/nicka101/AAWireless) adapter | 2.4 GHz mode available | 2.4 GHz Wi-Fi 4 | **Works** — users report it on forums |
| [Open Headunit](https://github.com/nicka101/open-headunit) | Various | 2.4 GHz documented | **Works** — project documents 2.4 GHz support |

The limitation is throughput: 2.4 GHz caps video at 720p instead of 1080p. For a car
screen (viewed at arm's length while driving), 720p is fine.

---

## Repository structure

```
docs/
  platform-overview.md        What is the CP1? Hardware, software, architecture
  how-wired-aa-works.md       The existing Android Auto stack, fully mapped
  why-wireless-works.md       CarPlay wireless proves every piece of infrastructure
  transport-injection.md      The Transport vtable and how to replace it
  ghidra-analysis.md          Ghidra decompilation: construction path, call order, frame format
  roadmap.md                  Phase-by-phase plan with time estimates
  implementation-plan.md      Step-by-step build plan (detailed)
  shell-access.md             How to get a command line on the head unit
  firmware-format.md          How firmware updates are packaged and signed
  emulation-results.md        What we learned by running firmware libraries on a PC

evidence/
  cplay-hostapd.conf          Actual CarPlay AP config extracted from firmware
  sshd-config.conf            SSH config showing empty-password access on port 5657
  serial-getty.txt            Serial console config showing root autologin
  google-aa-pems/             Extracted Google Automotive Link TLS certificates
    root-cert.pem             Self-signed root (O=Google Automotive Link, 2014–2044)
    client-cert.pem           Client cert (O=Google-Linux-Reference)
    private-key.pem           RSA private key matching the client cert

src/
  wifi_transport.cpp          LD_PRELOAD shim — vptr-swap AoapTransport to TCP
  orchestrator.cpp            Daemon: BT, Wi-Fi AP, mDNS, TCP accept, fd handoff
  common.h                    Shared fd-passing helpers (SCM_RIGHTS)
  Makefile                    Build for x86_64 Linux (native or cross-compile)
  aa-wifi.sh                  Launcher script
  extract-symbols.sh          Dump mangled names from live CP1 binaries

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

The Gen 4 CP1 head unit is found in:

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
