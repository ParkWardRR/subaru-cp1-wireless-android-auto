# Wireless Android Auto for Subaru Gen 4 (CP1)

Adding wireless Android Auto to the 2020–2022 Subaru Legacy, Outback, WRX, and BRZ head units.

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

## How the existing wired Android Auto works

When you plug your phone in via USB, here's what happens inside the head unit:

```
Your phone (USB cable)
    │
    ▼
AoapTransport::read() / write()     ← reads/writes raw bytes over USB
    │
    ▼
GalReceiver::queueIncoming()         ← Google's protocol layer (transport-agnostic)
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

The key insight: **`GalReceiver` doesn't know or care that it's talking over USB.**
It just receives bytes through `queueIncoming()`. If we feed it bytes from a Wi-Fi
socket instead of a USB cable, everything downstream (video, audio, touch input)
works exactly the same way.

We confirmed this by dumping the actual function table from the firmware binary:

```
Transport virtual methods (vtable at 0x3675405130):
  [0] ~AoapTransport()           destructor
  [1] ~AoapTransport()           deleting destructor
  [2] AoapTransport::abortReads()
  [3] AoapTransport::read(void*, ulong)    ← reads bytes from USB
  [4] AoapTransport::write(void*, ulong)   ← writes bytes to USB
```

To add wireless AA, we implement a new `WifiTransport` class with those same 5
methods — but instead of USB, they use a TCP socket connected to the phone over Wi-Fi.

## How wireless Android Auto will work

```
Your phone (Wi-Fi, no cable)
    │
    ▼
WifiTransport::read() / write()      ← reads/writes over TCP socket (new code)
    │
    ▼
GalReceiver::queueIncoming()         ← same Google protocol layer (unchanged)
    │
    ▼
(everything below is identical to wired AA — video, audio, touch all work)
```

The daemon runs these steps:

1. **Start a Wi-Fi hotspot** — clone CarPlay's `cplay-hostapd.conf` (already works in production)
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

## What's been proven so far

| Finding | How we know | Confidence |
|---------|-------------|------------|
| Transport vtable is exactly 5 methods | Dumped from `libaauto-aoap-transport.so` at address `0x3675405130` | High |
| TLS is handled above the Transport layer | Disassembly of `SslWrapper::init()` in `libaauto-receiver.so`; confirmed by emulation on x86_64 Linux — `SslWrapper::init(root=1284, client=1146, key=1703)` returned success | High |
| Google certificates are embedded in the firmware | Extracted 3 PEM files from `libaauto-developers-auth.so`: root cert (Google Automotive Link, 2014–2044), client cert (Google-Linux-Reference), RSA private key | High |
| startAoap sequence is 8 steps, only step 6 changes for Wi-Fi | Reconstructed from disassembly + log strings in `androidauto_ps` | High |
| GalReceiver has no public constructor | Emulation test: `calloc` + `init()` segfaults on internal mutexes. `GalReceiver::GalReceiver()` symbol = nil | High |
| Daemon must run inside androidauto_ps (LD_PRELOAD) | Consequence of no public constructor — can't build GalReceiver standalone | High |
| Wi-Fi AP mode works | CarPlay wireless uses it in production (`cplay-hostapd.conf`) | High |
| Bluetooth stack supports AA handshake | BlueZ 5.41 with RFCOMM, `sdptool`, ConnectionService arbitration | High |
| mDNS is running | `mdnsresponder` serves CarPlay's `_airplay._tcp`; can also serve `_androidcar._tcp` | High |
| `notifyStatus` enum has 14 values (400–413) | Emulation test: all values accepted without crash | High |
| AP+STA concurrency (Wi-Fi hotspot + home Wi-Fi at same time) | Multi-vif APIs present in CSR driver; production uses AP-only during sessions | Medium — **needs `iw list` on live unit** |

## What's still needed

### Must have (before writing code)

1. **A bench CP1 head unit** — 2020–2022 Outback or Legacy, part number prefix `86201AN`.
   Used units available on eBay for $200–400. Needed for live testing (don't experiment
   on your car's unit).

2. **`iw list` output from a live unit** — answers whether the Wi-Fi chip can run a
   hotspot and stay connected to home Wi-Fi at the same time. This is a one-command
   check once you have shell access.

### Implementation work

3. **`WifiTransport` shared library** — C++ shared library implementing the 5 Transport
   virtual methods over a TCP socket. Loaded into `androidauto_ps` via `LD_PRELOAD`.
   See [docs/transport-injection.md](docs/transport-injection.md).

4. **Orchestrator daemon** — manages the Bluetooth handshake, Wi-Fi hotspot lifecycle,
   mDNS advertisement, and TCP connection. Adapts logic from
   [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs). See
   [docs/implementation-plan.md](docs/implementation-plan.md).

5. **systemd integration** — on-demand service units (same pattern as CarPlay's
   `cplay-hostapd.service`).

## Repository structure

```
docs/
  platform-overview.md        What is the CP1? Hardware, software, architecture
  how-wired-aa-works.md       The existing Android Auto stack (reverse engineered)
  why-wireless-works.md       CarPlay wireless proves every piece of infrastructure
  transport-injection.md      The Transport vtable and how to replace it
  implementation-plan.md      Step-by-step build plan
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
| [sgayou/subaru-starlink-research](https://github.com/sgayou/subaru-starlink-research) | Gen 3 (Harman) root exploit | Different platform, but useful methodology |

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
- Reverse engineering experience (Ghidra, IDA — for remaining questions)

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
