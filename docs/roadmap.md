# Roadmap

What's done, what's next, and what order to do it in.

---

## Phase 1: Understand the system — DONE

Everything needed to design the solution, without touching the hardware.

| Task | Status | Output |
|------|--------|--------|
| Unpack and analyze firmware | Done | [platform-overview.md](platform-overview.md) |
| Map the Android Auto binary and its libraries | Done | [how-wired-aa-works.md](how-wired-aa-works.md) |
| Find the Transport seam (where USB I/O plugs in) | Done | [transport-injection.md](transport-injection.md) |
| Map wireless CarPlay to find reusable infrastructure | Done | [why-wireless-works.md](why-wireless-works.md) |
| Document shell access paths | Done | [shell-access.md](shell-access.md) |
| Document firmware update signing | Done | [firmware-format.md](firmware-format.md) |
| Emulate firmware libraries on x86_64 Linux | Done | [emulation-results.md](emulation-results.md) |
| Ghidra decompilation of core binaries | Done | [ghidra-analysis.md](ghidra-analysis.md) |
| Extract Google TLS certificates | Done | [evidence/google-aa-pems/](../evidence/google-aa-pems/) |

**What we learned:** The head unit's Android Auto stack has a clean separation
between "how bytes get here" (the Transport) and "what to do with them" (the
GalReceiver). Replace the Transport and everything else works. The Transport
has exactly 5 methods. The GalReceiver can't be built from scratch — our code
must run inside the existing AA process. Ghidra showed exactly where and how
to hook in.

---

## Phase 2: Get shell access on a live unit — NOT STARTED

One person with a bench CP1 unit needs to do three things:

| Task | Time | Why |
|------|------|-----|
| Get a spare CP1 unit | — | 2020–2022 Outback or Legacy, $200–400 on eBay |
| Get a shell (SSH or serial) | 1 hour | SSH: `ssh -p 5657 adit-service@<ip>` (empty password). Serial: 3.3V UART at 115200 baud, root autologin. See [shell-access.md](shell-access.md) |
| Run `iw list` | 5 min | Answers whether Wi-Fi can run a hotspot and stay connected to another network simultaneously. This is the **one remaining question** from Phase 1. |

**If AP+STA works:** AA hotspot runs on a second virtual interface (`wlan1`)
alongside the head unit's normal Wi-Fi connection. Best case.

**If AP-only:** AA hotspot takes over the radio (same as CarPlay does today).
One wireless projection at a time. Still works fine.

---

## Phase 3: Build the Wi-Fi Transport library — NOT STARTED

Write `libaauto-wifi-transport.so`, a C++ shared library that replaces USB
transport with Wi-Fi transport inside the head unit's AA process.

| Task | Estimated time | Depends on |
|------|---------------|------------|
| Scaffold the `LD_PRELOAD` library (interpose two symbols, call originals via `dlsym`) | 1 day | Nothing — can start from firmware analysis alone |
| Implement 5 `WifiTransport` virtual methods (`read`/`write`/`abortReads`/dtors) over TCP | 1 day | Scaffold |
| Test on the bench unit with a mock TCP connection | 1–2 days | Phase 2 (shell access) |
| Wire up `notifyStatus` reporting (400/410 on success, 401–403/411–413 on errors) | Half day | Scaffold |
| Test with a real phone (needs orchestrator, see below) | 2–3 days | Orchestrator MVP |

**What this produces:** A `.so` file you drop onto the head unit. When loaded
into `androidauto_ps` via `LD_PRELOAD`, it intercepts the USB transport creation
and swaps in a Wi-Fi transport instead.

**How it hooks in (from Ghidra analysis):**
1. Intercept `AoapDevice::switchDevice` → return 0 (skip USB switch)
2. Intercept `AoapTransport` constructor → call the original (get a properly
   built base object for free), then replace the 5 I/O methods with Wi-Fi versions
3. The existing process does the rest — starts the reader/writer threads, which
   call your `read`/`write` on the TCP socket

---

## Phase 4: Build the orchestrator — NOT STARTED

A daemon that manages the wireless connection lifecycle. Can be built partly
in parallel with Phase 3.

| Task | Estimated time | Depends on |
|------|---------------|------------|
| Wi-Fi hotspot (clone `cplay-hostapd.conf`, start/stop on demand) | Half day | Phase 2 |
| DHCP server (clone CarPlay's `cplay-dhcpd.conf`, use `10.0.1.0/24`) | Half day | Phase 2 |
| Bluetooth AA profile advertisement (BlueZ 5.41, `ConnectProhibit*` arbiter) | 1–2 days | Phase 2 |
| RFCOMM handshake (exchange Wi-Fi credentials with phone, protobuf) | 1–2 days | BT advertisement |
| mDNS `_androidcar._tcp` registration (via existing `mdnsresponder`) | Half day | Phase 2 |
| TCP server (accept phone connection, hand socket fd to Transport library) | Half day | Transport library scaffold |
| Wired/wireless arbitration (yield when USB cable is plugged in) | Half day | TCP server |

**Reference implementation:** [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs)
does all of this for a Raspberry Pi. The protocol logic (BT handshake, protobuf
exchange, mDNS) transfers directly — only the "talk to the head unit" part changes.

---

## Phase 5: Integration and persistence — NOT STARTED

Make it survive reboots and work smoothly in a car.

| Task | Estimated time |
|------|---------------|
| systemd units (`aa-hostapd.service`, `aa-wireless.service`) — on-demand, not boot-enabled | Half day |
| Wired-prefer policy (stop wireless when USB cable detected) | Half day |
| Power management (stop AP/BT on ignition-off via `VehicleInformationServices`) | Half day |
| Document the re-install procedure (OTA updates will overwrite the mod) | Half day |
| In-car testing (pairing, reconnection, phone calls, navigation, coexistence with CarPlay) | 2–3 days |

---

## Phase 6: Fallback — IF NEEDED

If in-process transport injection proves too fragile:

**Option A:** External **Raspberry Pi Zero 2 W** in the USB port running
[WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle).
Works today, proven on 2.4 GHz, zero head unit modification. Everything learned
in Phases 1–4 (AP config, BT profiles, AA protocol) informs that build too.

**Option B:** USB loopback via `functionfs` (`usb_f_fs` is present in firmware,
`f_accessory` is not). Present a virtual USB AA device to the head unit's own
AA stack. Still requires in-process presence (`LD_PRELOAD`) since GalReceiver
has no public constructor.

---

## Risks

| Risk | Likelihood | What happens | Mitigation |
|------|-----------|--------------|------------|
| Wi-Fi chip doesn't support AP+STA | Medium | Only one wireless projection at a time | That's fine — same as CarPlay today |
| `LD_PRELOAD` injection breaks on firmware update | Medium | New firmware version shifts addresses | Pin to known version; test before updating |
| `ConnectionService` rejects our BT request | Low | Can't advertise to phones | Follow exact `ConnectProhibit*` pattern from CarPlay |
| OTA update wipes the mod | High | Have to re-install | Document the procedure (SCP + systemctl) |
| 2.4 GHz Wi-Fi stutters during video | Low | Choppy playback | 720p is sufficient; channel tuning helps |

---

## Who can help

| Skill | Where it's needed |
|-------|--------------------|
| **A spare CP1 unit** | Phase 2 — literally one `iw list` command unblocks everything |
| **C++ / Linux systems** | Phase 3 — the Transport library is ~200 lines of C++ |
| **Rust or C++** | Phase 4 — the orchestrator adapts aa-proxy-rs |
| **Ghidra / binary analysis** | Remaining questions (if any come up during implementation) |
| **Car to test in** | Phase 5 — in-car testing after bench validation |
