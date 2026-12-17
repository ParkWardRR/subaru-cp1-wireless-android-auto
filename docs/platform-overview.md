# Platform Overview: Subaru Gen 4 CP1

The "CP1" is the head unit (the touchscreen computer in the dashboard) used in
2020–2022 Subaru Legacy and Outback, and 2022–2023 WRX and BRZ. It has the large
11.6-inch portrait touchscreen. Subaru doesn't publish the internal name — "CP1"
comes from the community; Subaru's parts catalog calls it "Gen 4 Denso."

This document describes what's inside it, based on firmware analysis of
`Version13(RC2304)_F31BMM151-680`.

## Which cars have this unit?

| Model year | Vehicle | Screen size | Head unit generation |
|------------|---------|-------------|----------------------|
| 2020–2022 | Legacy | 11.6" | Gen 4 CP1 |
| 2020–2022 | Outback | 11.6" | Gen 4 CP1 |
| 2022–2023 | WRX | 11.6" | Gen 4 CP1 |
| 2022–2023 | BRZ | 8.0" or 11.6" | Gen 4 CP1 (11.6" trims) |

The 2023+ models use "CP1.5," which is a different generation with different
firmware. This research does not apply to CP1.5.

## Architecture: two operating systems, one box

The CP1 doesn't run a single operating system. It runs a **QNX hypervisor** (a
small, real-time OS that manages hardware) which hosts one or more **Linux virtual
machines** (guests). Think of it like a computer running a virtual machine inside
another OS — except the "host" is QNX (a real-time OS used in cars and medical
devices) and the "guest" is Linux (where Android Auto, CarPlay, and the UI run).

```
┌─ QNX Hypervisor (host) ─────────────────────────────────────┐
│  QNX_rfs.img (600 MB, QNX6 filesystem, A/B dual-root)       │
│  Manages: CPU cores, GPU, USB, storage, real-time tasks      │
│                                                               │
│  ┌─ Linux Guest VM ────────────────────────────────────────┐ │
│  │  Linux_rfs.img (3.4 GB ext4 filesystem, A/B dual-root) │ │
│  │  Kernel: 4.9.52-i915-gvt_qnx                           │ │
│  │  Distro: mel-automotive-adit (ADIT Genivi6)             │ │
│  │  Hostname: gr-mrb-64                                    │ │
│  │                                                          │ │
│  │  Runs: Android Auto, CarPlay, Bluetooth audio,          │ │
│  │        navigation, HMI (touchscreen UI), Wi-Fi          │ │
│  └──────────────────────────────────────────────────────────┘ │
│                                                               │
│  hvImage_abl_emmc.img (32 MB hypervisor boot image)          │
│  bzImage (6.2 MB Linux kernel)                               │
└───────────────────────────────────────────────────────────────┘
```

**Evidence from firmware:**
- `/etc/os-release` in `Linux_rfs.img` identifies the distro as `mel-automotive-adit`
  (ADIT embedded Linux Platform — Genivi6)
- The kernel version string is `4.9.52-i915-gvt_qnx-g1a7e35a` — the `gvt_qnx` suffix
  means Intel GPU virtualization for the QNX hypervisor
- Hypervisor VM config files (`linux.config_1` through `linux.config_6`) define the guest:
  3 CPU cores (`runmask 2,3`), virtio-net at `172.16.21.3/24`, i915 GVT GPU passthrough

**What "ADIT Genivi6" means:** ADIT (a subsidiary of Robert Bosch) built this Linux
distribution on the GENIVI automotive platform (now called COVESA). It uses `systemd`
for service management, GStreamer for media, Wayland/Weston for graphics, and standard
Linux tools. If you've used Linux before, you'll find it familiar.

## The hardware inside

The CP1 is not made by a single company. Three vendors supply major components,
identified by the firmware's `.KWI` loader files:

| Vendor | Component | Loader file | Role |
|--------|-----------|-------------|------|
| **Denso** | VCPU (main processor board) | `LOADING_VCP.KWI` (452 KB) | Intel Atom x86_64 SoC, runs QNX + Linux |
| **Yamaha** | Audio DSP | `LOADING_ADP.KWI` (201 KB) | Digital signal processing for the speakers |
| **Clarion** | Radio tuner | `LOADING_TUN.KWI` (4.6 MB) | AM/FM/SiriusXM radio reception |

### Wi-Fi and Bluetooth chip

The Wi-Fi/BT chip is a **CSR 4422666C** (Cambridge Silicon Radio, now owned by
Qualcomm). Some online teardowns incorrectly identify it as a Qualcomm chip — it's
CSR's own design with a proprietary driver stack, not a standard Qualcomm/Atheros part.

**Evidence from firmware:**
- Firmware blobs: `lib/firmware/CSR_4422666C_*.hcf` (CSR's `.hcf` format)
- Driver binary: `csr_wifi_application` with CSR-specific APIs:
  `CsrWifiSmeApBeaconingStartReq`, `CsrWifiNmeApStart`, `CsrWifiSmeSetInterfaceMode`
- Wi-Fi setup script `kns_wifi.sh`:
  `csr_wifi_application --wifi-on --wifi-address 00:02:5b:77:88:99`
  (`00:02:5b` is a CSR/Qualcomm MAC OUI prefix)
- A second driver `mwifiex_pcie` (Marvell) is also present in the firmware but may be
  for a different SKU or fallback path

### Key specs

| Spec | Value | Evidence |
|------|-------|----------|
| CPU | Intel Atom x86_64 | Firmware binaries are all x86_64 ELF; kernel string `4.9.52-i915-gvt_qnx` |
| GPU | Intel integrated (i915) | Kernel config: `CONFIG_DRM_I915_GVT`; Weston compositor runs directly |
| Wi-Fi | 2.4 GHz 802.11b/g/n (Wi-Fi 4) | `cplay-hostapd.conf`: `hw_mode=g`, `ieee80211n=1` (no `a` or `ac` mode) |
| Bluetooth | 4.0 (BlueZ 5.41) | `bluetoothd` present; `btaudio.service`, `rfcomm`, `sdptool` |
| Storage | eMMC | QNX mount scripts reference `/dev/hda6`, `/dev/hda7` (A/B partitions) |
| Display | 11.6" 1080-pixel-wide portrait | `carplay.cfg`: display `1080x1172@30`; Weston surface IDs in configs |
| Network (internal) | virtio-net `172.16.21.3/24` | `linux.config_1`: MAC `a0:b0:c0:d0:e0:f1`, static IP |

## Software stack

The Linux guest runs dozens of services. Here are the ones relevant to this project:

| Service | Binary | Size | Role |
|---------|--------|------|------|
| Android Auto | `androidauto_ps` | 3.7 MB | Wired AA projection (USB/AOAP only) |
| CarPlay | `carplayd` + `carplay_ps` | 29 KB + 3.7 MB | Wireless + wired CarPlay (AirPlay protocol) |
| Bluetooth audio | `btaudio_ps` | — | A2DP streaming, hands-free profile |
| Wi-Fi setup | `csr_wifi_application` | — | CSR driver control, AP/STA mode |
| Wi-Fi (STA) | `connmand` | — | Station mode — connects to home Wi-Fi |
| Wi-Fi (AP) | `hostapd` | 943 KB | Access point mode — creates Wi-Fi hotspot |
| mDNS | `mdnsresponder` | — | Bonjour/mDNS for service discovery |
| Compositor | `weston` | — | Wayland display server (renders the screen) |
| HMI | Qt 5.3 + SWF/Flash | — | The touchscreen UI you interact with |
| Mode arbiter | `mode_mediator_service` | 2.1 MB | Audio source routing (does NOT manage Wi-Fi) |
| BT arbiter | `ConnectionService` | — | Bluetooth device policy (CarPlay, AA, A2DP) |
| IPC bus | `service_bus.ko` | 113 KB | Denso kernel module for inter-process communication |

### Graphics and UI

The screen is driven by **Weston** (a Wayland compositor). The user interface is
built with **Qt 5.3** and uses **SWF (Flash) files** for view layouts — an unusual
choice that reflects the automotive supply chain's long development cycles.

Android Auto views are defined in:
```
hmi_contents/VIEW_MODE_ANDROIDAUTO*/
```

Each projection source (Android Auto, CarPlay) gets a Wayland surface with a fixed ID.
Android Auto uses surface ID `5634` for both video and touch input.

## User accounts and access

Three user accounts exist on the Linux guest (from `/etc/shadow`):

| User | Password | Shell | Notes |
|------|----------|-------|-------|
| `root` | SHA-512 hash, randomized | `/bin/sh` | Not crackable by dictionary attack |
| `adit-service` | **Empty** (no password) | `/bin/bash` | SSH access on port 5657 |
| `20sbrKenpro` | SHA-512 hash, randomized | — | Unknown purpose (Denso internal?) |

**SSH is enabled** on port 5657 with `PermitEmptyPasswords yes` (from `sshd_config`).
The `adit-service` account has no password, so if you can reach the head unit's
network, you can SSH in with just:

```
ssh -p 5657 adit-service@<head-unit-ip>
```

**Serial console** (`ttySC0`) has root autologin at 115200 baud (from
`serial-getty-ttySC0.service`: `agetty --autologin root`). Physical access to
the debug header on the board gives an instant root shell.

See [shell-access.md](shell-access.md) for detailed instructions.

## Firmware versioning

| Field | Value |
|-------|-------|
| Platform version | `F31BMP151-680` |
| SoC version | `F31BMM151-680` |
| Linux version | `F31BML151-604` |
| Build | RC2304 (July 2023) |
| Package | `Version13(RC2304)_F31BMM151-680(Mid).zip` (1.9 GB) |

The `F31B` prefix identifies this as a 2021-era Legacy/Outback platform.
"Mid" means the mid-tier configuration (11.6-inch, non-navigation).

Firmware updates are delivered as USB packages or over-the-air. The update
mechanism (`soft_vup`) uses RSA-2048 signature verification — you cannot install
a modified firmware image without the signing key. See
[firmware-format.md](firmware-format.md) for details.
