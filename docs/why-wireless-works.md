# Why Wireless Android Auto Is Possible on the CP1

The CP1 head unit already runs wireless CarPlay. This means every piece of
infrastructure that wireless Android Auto needs — Wi-Fi hotspot, Bluetooth
pairing, mDNS discovery, DHCP — is already built, tested, and shipping in
production firmware. The only missing piece is the Android Auto protocol itself.

This document walks through the wireless CarPlay implementation extracted from
firmware `Version13(RC2304)_F31BMM151-680` and maps each component to its
Android Auto equivalent.

---

## How wireless CarPlay works inside the CP1

When an iPhone connects wirelessly, the head unit runs this stack:

```
cplay-hostapd.service  --> hostapd (wlan0, WPA2, 2.4 GHz)
cplay-dhcpd.service    --> dhcpd (10.0.0.0/24)
bluetooth.service      --> BT pairing (iPhone finds the car)
mdnsresponder          --> Bonjour (_airplay._tcp, _raop._tcp, etc.)
        |
        v
carplay.service --> carplayd (29 KB binary)
                      |  links: libcarplay-plugin-core.so (1.4 MB)
                      |         = Apple AirPlay receiver stack
                      |         Bonjour advertiser, HTTP/RTSP server,
                      |         AirPlay screen mirroring (H.264),
                      |         RTP/RTCP audio, NTP clock, MFi auth
                      v
              libcarplay-gstreamer.so --> Weston (screen surface)
              carplay_ps (3.7 MB)    --> /dev/service_bus --> HMI
```

The firmware includes a smoketest that exercises the whole stack:

```
carplay-smoketest -wl -autotest=90 -ssid=MyAccess -passphrase=MyPassphrase -channel=6
```

This command starts hostapd, starts DHCP, pairs over Bluetooth, launches
`carplayd`, and expects an iPhone screen on the display with working touch input.

---

## The Wi-Fi hotspot (access point)

The head unit creates a small Wi-Fi network that the phone joins. This is
configured in `cplay-hostapd.conf`, extracted from the firmware:

```ini
# From etc/hostapd/cplay-hostapd.conf (actual firmware file)
interface=wlan0
driver=nl80211
ssid=CarPlay-WiFi
hw_mode=g                    # 2.4 GHz (802.11g/n)
ieee80211n=1                 # Wi-Fi 4 (802.11n) enabled
channel=6
wpa=2                        # WPA2
wpa_passphrase=mypasscode
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP

# Apple-specific: identifies this as a vehicle
interworking=1
venue_group=10               # "Vehicular" per Apple CarPlay spec
venue_type=1                 # "Automobile or Truck"
```

DHCP is handled separately:

```
# From cplay-dhcpd.service
Environment="WLAN_INTERFACE=wlan0"
ExecStartPre=ifconfig wlan0 up 10.0.0.1
# dhcpd range: 10.0.0.3 - 10.0.0.253
```

### The hotspot starts on demand, not at boot

Evidence: `cplay-hostapd.service` and `cplay-dhcpd.service` are **absent** from
all `multi-user.target.wants/` directories. They are started and stopped only when
a CarPlay wireless session begins, via `systemctl start cplay-hostapd`.

This matters for Android Auto: we follow the same on-demand pattern. Start the
hotspot when a phone wants wireless AA, stop it when the session ends.

### mode_mediator does not manage Wi-Fi

The `mode_mediator_service` binary (2.1 MB) was searched for Wi-Fi-related strings.
Result: **zero matches** for `wlan`, `hostapd`, `softap`, or `cplay`. It handles
only audio routing:

```
Strings found in mode_mediator_service:
  SINK_CARPLAY_*     (CarPlay audio sink)
  SINK_AAUTO_*       (Android Auto audio sink)
  SINK_BTA*          (Bluetooth A2DP audio sink)
```

Wi-Fi is managed independently of mode_mediator. For AA, this means no special
mode_mediator integration is needed for the Wi-Fi hotspot.

---

## Three independent Wi-Fi managers

The CP1 has three separate systems that use the Wi-Fi radio:

| Manager | Role | Interface |
|---------|------|-----------|
| `connmand` (connman) | Station mode — connecting to your home Wi-Fi | `wlan0` |
| `cplay-hostapd.service` | Access point mode — CarPlay wireless hotspot | `wlan0` (on demand) |
| `libWifiHotspotServicesvcontainer` | Passenger Wi-Fi hotspot (HMI feature) | separate interface |

Connman and hostapd both want `wlan0`. Production resolves this by running hostapd
only during CarPlay sessions (the on-demand pattern). Connman's config has
`SingleConnectedTechnology = false`, meaning it allows other managers to take the
radio.

Whether the hardware supports running both at the same time (AP + station) is an
open question. The CSR driver has multi-interface APIs (`CsrWifiSmeInterfaceAddReq`,
`CsrWifiNmeApStaRemove`), and hostapd has `capa.num_multichan_concurrent` support,
but production only uses AP-alone during sessions. A single `iw list` command on a
live unit will answer this definitively.

---

## mDNS discovery

mDNS lets devices find each other on a local network by name instead of IP address.
The CP1 runs `mdnsresponder` (Apple's Bonjour implementation) for CarPlay. It
advertises these services:

| Service type | Purpose |
|--------------|---------|
| `_airplay._tcp` | AirPlay screen mirroring (primary) |
| `_raop._tcp` | Remote Audio Output Protocol (AirPlay audio) |
| `_carplay-ctrl._tcp` | CarPlay control channel |
| `_hap._tcp` | HomeKit Accessory Protocol (pairing) |
| `_mfi-config._tcp` | MFi configuration |

For wireless Android Auto, we register one additional service on the same
`mdnsresponder` that's already running:

```
_androidcar._tcp    (Google's service type for wireless AA discovery)
```

No new daemon needed. One `dns-sd -R` command or a programmatic call to the
mdnsresponder API is enough.

---

## Bluetooth coexistence

The CP1 has one Bluetooth adapter (`hci0`), shared between three users:

| Component | What it does |
|-----------|--------------|
| `btaudio_ps` | Bluetooth audio (A2DP music playback) |
| `CCarplayBTControl` (in carplay_ps) | CarPlay Bluetooth pairing |
| `BluetoothAudioDeviceService` (in androidauto_ps) | Android Auto Bluetooth (currently wired-only) |

These coordinate through **ConnectionService**, a central arbiter on the head
unit's internal IPC bus (`/dev/service_bus`). The pattern:

1. Before using Bluetooth, a service sends `ConnectProhibitReq_SubmitOrder`
2. ConnectionService tells other services to yield (`ConnectProhibitState_Notification`)
3. When done, the service releases its hold
4. Other services resume

For wireless AA's Bluetooth handshake (exchanging Wi-Fi credentials with the phone),
we follow this same `ConnectProhibit*` pattern. The arbitration mechanism already
exists — we just register as another participant.

Evidence: `btaudio_ps` already tracks `enCarPlayConnectStatus` / `enCarPlayState`
and yields A2DP when CarPlay is active. The same logic applies to yielding for AA.

---

## CarPlay's split architecture vs. Android Auto's single process

CarPlay uses two separate processes with no direct IPC between them:

```
carplayd (29 KB)        — Apple protocol endpoint (AirPlay, Bonjour, RTSP)
carplay_ps (3.7 MB)     — Subaru service wrapper (HMI, /dev/service_bus)
```

Verified: `nm -D` on both binaries shows no shared symbols. No shared socket paths.
Both are independent `service_bus` clients that coordinate via events.

Android Auto is simpler: **`androidauto_ps` is a single process** that handles both
the Google protocol (`GalReceiver`) and the Subaru HMI integration. This makes
transport injection easier — everything is in one address space.

---

## Mapping: what CarPlay has, what AA needs

| CarPlay (works today) | Android Auto equivalent (to build) |
|----------------------|-------------------------------------|
| `cplay-hostapd.conf` (SSID `CarPlay-WiFi`, ch 6) | `aa-hostapd.conf` (clone, change SSID, use ch 1 to avoid overlap) |
| `cplay-dhcpd.conf` (10.0.0.0/24) | `aa-dhcpd.conf` (10.0.1.0/24, different subnet) |
| `mdnsresponder` advertising `_airplay._tcp` | Same `mdnsresponder`, also advertise `_androidcar._tcp` |
| `bluetooth.service` + MFi pairing | BlueZ AA profile + RFCOMM handshake (no MFi needed) |
| `carplayd` + `libcarplay-plugin-core.so` (AirPlay stack) | `WifiTransport` → `GalReceiver` (already in `androidauto_ps`) |
| `carplay_ps` → `/dev/service_bus` → HMI | `androidauto_ps` → `/dev/service_bus` → HMI (already works) |
| `carplay-smoketest -wl` | Our own test harness |
| `mode_mediator` audio routing | Same (already routes `SINK_AAUTO_*`) |

The left column is proven, shipping firmware. The right column reuses the same
infrastructure with minor config changes — except for the `WifiTransport`, which
is the one piece of genuinely new code.

---

## 2.4 GHz is not a blocker

A common misconception is that wireless Android Auto requires 5 GHz Wi-Fi.
Multiple real-world projects prove otherwise:

| Project | Hardware | Wi-Fi | Band | Wireless AA works? |
|---------|----------|-------|------|--------------------|
| [WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle) | Raspberry Pi Zero W | Wi-Fi 4 | 2.4 GHz only | **Yes** — entire project built on this |
| [AAWireless](https://github.com/nicka101/AAWireless) | Custom adapter | Wi-Fi 4/5 | 2.4 or 5 GHz | **Yes** in both bands |
| [Open Headunit](https://github.com/nicka101/open-headunit) | Various Linux | Wi-Fi 4+ | 2.4 GHz documented | **Yes** |

The practical impact of 2.4 GHz: video resolution caps at 720p instead of 1080p,
and latency may be slightly higher in crowded RF environments (apartment parking
garages, dense urban areas). For a car display viewed at arm's length, 720p is
more than sufficient. Channel selection (1, 6, or 11 — the non-overlapping 2.4 GHz
channels) helps with interference.

---

## Summary

Every infrastructure component that wireless Android Auto needs is already running
inside the CP1 for wireless CarPlay:

- Wi-Fi hotspot: `hostapd` with `nl80211`, 2.4 GHz, WPA2 — **working**
- DHCP server: `dhcpd` on `wlan0` — **working**
- mDNS discovery: `mdnsresponder` — **running**
- Bluetooth arbitration: `ConnectionService` with `ConnectProhibit*` — **working**
- Display rendering: Weston/Wayland + GStreamer + Intel MFX — **working** (AA uses it for wired already)
- HMI integration: `/dev/service_bus` state publishing — **working** (AA uses it for wired already)

The only new code is a `WifiTransport` class (5 virtual methods wrapping a TCP
socket) and an orchestrator that manages the Bluetooth handshake and hotspot
lifecycle. See [transport-injection.md](transport-injection.md) for the technical
details.
