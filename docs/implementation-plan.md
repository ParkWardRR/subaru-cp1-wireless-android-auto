# Implementation Plan

How to add wireless Android Auto to the Subaru Gen 4 CP1 head unit, step by step.

---

## Step 1: Get shell access (days 1–2)

You need a command line on the head unit's Linux guest before you can do anything.

**Get a bench unit first.** Source a spare CP1 from a 2020–2022 Outback or Legacy
(part number prefix `86201AN`, firmware ID prefix `F31B*`). Used units are $200–400
on eBay or car-part.com. Do all development on this bench unit — not on your car.

Two access paths are confirmed in firmware. Try whichever you can reach first:

### SSH (network, non-root)

The head unit runs an SSH server on port 5657. The `adit-service` user has an empty
password. From the firmware's `sshd_config`:

```
ListenStream=0.0.0.0:5657
PermitEmptyPasswords yes
PermitRootLogin no
```

Connect with:
```sh
ssh -p 5657 adit-service@<head-unit-ip>
# press Enter when asked for password (it's empty)
```

This lands you as `adit-service` (not root). To install and test the daemon, you'll
need root. Escalation paths: writable systemd units, setuid binaries, kernel 4.9.52
local privilege escalation CVEs. See [shell-access.md](shell-access.md) for details.

### Serial console (physical, instant root)

The head unit board has an SC16IS752 UART chip. Connect a 3.3V USB-serial adapter to
TX, RX, and GND at 115200 baud:

```sh
picocom -b 115200 /dev/ttyUSB0
```

The firmware configures automatic root login on serial:
```
ExecStart=/sbin/agetty --autologin root -L 115200 ttySC0 vt100
```

You get a root shell immediately with no password.

**Deliverable:** A working shell on the bench unit.

---

## Step 2: Survey live system + emulation (days 2–5)

Most architectural questions have already been answered by static firmware analysis.
Only one question still needs a live unit.

### The one live-unit question: AP+STA concurrency

Can the Wi-Fi chip run a hotspot (AP mode) and stay connected to another Wi-Fi
network (STA mode) at the same time?

```sh
iw list | grep -A 20 "valid interface combinations"
```

**If it shows AP+STA combinations:** The AA hotspot can coexist with the head unit's
home Wi-Fi connection. Use a second virtual interface (`wlan1`) for the AA hotspot.

**If it shows AP-only or "not supported":** The AA hotspot takes over the radio.
This is fine — it's the same pattern CarPlay uses today (hotspot starts on demand,
stops when the session ends).

### Emulation results (already done)

We ran the firmware's `libaauto-receiver.so` on an x86_64 Linux PC to test
the internals without needing the actual head unit. Results:

| Test | Result | Evidence |
|------|--------|----------|
| TLS certificate loading | Confirmed | `SslWrapper::init(root=1284, client=1146, key=1703)` returned success (exit 0) |
| Transport status enum | Confirmed | All 14 values (0x190–0x19D / 400–413) accepted without crash. Ghidra decompilation recovered semantics: 400–403 write / 410–413 read = OK / error / I-O-error (throttled) / timeout; only caller is `AoapTransport::validateTransfer` |
| Symbol resolution | Confirmed | `GalReceiver::init`, `start`, `queueIncoming`, `Transport::notifyStatus`, `SslWrapper::init` all found |
| GalReceiver standalone | **Blocked, but understood** | No public constructor — `GalReceiver::GalReceiver()` = nil in every symbol table, because the default ctor is **fully inlined into `androidauto_ps`'s `Session::Session` @ `0x652780`** (`operator_new(0x1ac0)` + member ctors, `shared_ptr` member at Session +0xa0/+0xa8; dtor inlined too). Not placement-new, not a friend factory — there is no symbol to interpose, and none is needed (see transport-injection.md) |

The last row is important: **GalReceiver cannot be constructed outside of
`androidauto_ps`.** The head unit's AA binary creates it internally. This means our
Wi-Fi Transport code must run *inside* `androidauto_ps` (using `LD_PRELOAD` to inject
our shared library), not as a separate program.

This is not a problem — it's actually the cleaner approach. We inject our code into
the existing process and hook the transport layer, leaving everything else untouched.

See [emulation-results.md](emulation-results.md) for the full test log.

**Deliverable:** AP+STA answer from live unit. (Emulation is already done.)

---

## Step 3: Build and deploy the daemon (days 4–14)

Two components to build:

### Component 1: Wi-Fi Transport shim (`libaauto-wifi-transport.so`)

A C++ shared library that replaces the USB transport with a Wi-Fi (TCP) transport.

The existing USB transport (`AoapTransport`) has exactly 5 virtual methods. We know
this from dumping the vtable at address `0x3675405130` in the firmware:

| # | Method | What our version does |
|---|--------|-----------------------|
| 0 | `~Transport()` (destructor) | Close the TCP socket |
| 1 | `~Transport()` (deleting destructor) | Same, with `delete this` |
| 2 | `abortReads()` | `shutdown(sockfd, SHUT_RD)` — stop blocking reads |
| 3 | `read(void* buf, ulong len)` | `recv(sockfd, buf, len, 0)` — read from phone over Wi-Fi |
| 4 | `write(const void* buf, ulong len)` | `send(sockfd, buf, len, 0)` — write to phone over Wi-Fi |

The constructor takes two arguments (same pattern as `AoapTransport`):
```cpp
WifiTransport(std::shared_ptr<GalReceiver> rx, int sockfd);
```

This library loads into `androidauto_ps` via `LD_PRELOAD`. It interposes two
PLT-imported symbols:

| Symbol | PLT | Effect |
|--------|-----|--------|
| `AoapDevice::switchDevice(…)` | — | Return 0 → skip USB AOA switch |
| `AoapTransport::AoapTransport(shared_ptr<GalReceiver>, aoapTransportInfo_t*)` | `0x512f30` | Receives the live `shared_ptr<GalReceiver>` → vptr swap to WifiTransport |

**The vptr-swap recipe** (from Ghidra decompilation):
1. Call the **original** `AoapTransport` ctor via `dlsym(RTLD_NEXT,…)` — gets a
   fully constructed `Transport` base (embedded reader/writer threads, status states,
   the `shared_ptr`) for free, with no USB work
2. Overwrite `*(void**)this` with `WifiTransport`'s vtable (5 slots)
3. Store the Wi-Fi socket fd in a side table keyed by `this` (object is `0xa8` bytes —
   allocation size baked into `androidauto_ps`, cannot grow it)

After the ctor returns, `androidauto_ps` calls `Transport::start(0,0,0,0)` which
starts `GalReaderThread` + `GalWriterThread` — both are members of the Transport
and call virtual `read`/`write` on your vptr.

TLS, protobuf parsing, video decoding, audio playback, touch input — all untouched.
The `SslWrapper` inside `GalReceiver` uses the same embedded Google certificates
regardless of whether the bytes arrive over USB or Wi-Fi.

**Build target:** `x86_64-unknown-linux-musl` (static binary, no dependency on the
head unit's C library) or link against the CP1's sysroot.

### Component 2: Orchestrator daemon

Manages the wireless connection lifecycle. Adapts protocol logic from
[aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs):

1. **Start Wi-Fi hotspot** — clone CarPlay's `cplay-hostapd.conf`:
   ```ini
   interface=wlan0
   driver=nl80211
   ssid=SubaruAA
   hw_mode=g
   channel=1          # offset from CarPlay's channel 6
   ieee80211n=1
   wpa=2
   wpa_passphrase=<generated-per-unit>
   wpa_key_mgmt=WPA-PSK
   rsn_pairwise=CCMP
   ```

2. **Start DHCP** — separate subnet from CarPlay:
   ```sh
   ip addr add 10.0.1.1/24 dev wlan0
   dnsmasq --interface=wlan0 --dhcp-range=10.0.1.100,10.0.1.200,12h
   ```

3. **Bluetooth advertisement** — register AA profile via BlueZ 5.41 D-Bus. Must
   coordinate with the head unit's `ConnectionService` (submit `ConnectProhibitReq`
   before advertising, same pattern CarPlay and `btaudio` use):
   ```sh
   bluetoothctl <<EOF
   power on
   discoverable on
   agent NoInputNoOutput
   default-agent
   EOF
   ```

4. **mDNS advertisement** — the head unit already runs `mdnsresponder` (for
   CarPlay's `_airplay._tcp`). Register the Android Auto service:
   ```sh
   dns-sd -R "SubaruAA" _androidcar._tcp local 5288
   ```

5. **Accept TCP connection** from the phone and hand the socket file descriptor to
   the `WifiTransport` shim.

6. **Wired/wireless arbitration** — monitor USB uevents. When a cable is plugged in,
   stop the wireless daemon and let the stock `AoapTransport` handle wired AA.

**Build:** `cargo build --target x86_64-unknown-linux-musl --release` (if Rust) or
cross-compile with the CP1 sysroot (if C++).

**Deploy:**
```sh
scp -P 5657 target/release/subaru-aa-wireless adit-service@<hu-ip>:/tmp/
scp -P 5657 libaauto-wifi-transport.so adit-service@<hu-ip>:/tmp/
```

---

## Persistence

Once wireless AA works on the bench, make it survive reboots:

1. **systemd units** — `aa-hostapd.service`, `aa-dhcpd.service`,
   `aa-wireless.service`. On-demand, not boot-enabled (same pattern as CarPlay's
   `cplay-hostapd.service`). The daemon starts the chain when a phone requests
   wireless AA.

2. **Wired-prefer policy** — monitor USB uevents. When a cable is plugged in, stop
   the wireless daemon and let stock wired AA take over.

3. **OTA updates will overwrite the mod.** The head unit's updater (`soft_vup`) uses
   RSA-2048 signatures — we can't modify the signed update packages. Accept this:
   document the re-install procedure (SCP the files, `systemctl enable` the units).

4. **Power management** — stop the Wi-Fi hotspot and Bluetooth advertisement when the
   ignition is off. Listen for the signal from `VehicleInformationServices` or
   `PRCMServices` (both present in the firmware).

---

## Risks

| Risk | Likelihood | Mitigation |
|------|-----------|------------|
| AP+STA not supported (hotspot is exclusive) | Medium | Serialize: one wireless projection at a time; wired-prefer |
| `LD_PRELOAD` injection is fragile across firmware versions | Medium | Pin to known firmware version; test before updating |
| `queueIncoming` data flow differs from static analysis | Low | Ghidra-confirmed: `GalReaderThread::run` calls `readOrFail` (loops on virtual `read`) → `queueIncoming(IoBuffer)`; frame format fully recovered statically |
| `ConnectionService` rejects our Bluetooth connect request | Low | Follow exact `ConnectProhibit*` pattern from CarPlay |
| `notifyStatus` enum values cause unexpected behavior | Low | Ghidra decompilation recovered semantics: report 400/410 on successful write/read, 401/402/403 and 411/412/413 on failures; 404–409 are unhandled by the base class (logged + forwarded as 420). Exact spellings need live DLT |
| OTA update wipes the mod | High | Document re-install (SCP + systemctl); accept it |
| 2.4 GHz Wi-Fi stutters during video | Low | 720p is sufficient for car use; tune channel selection |

## Fallback

If the in-process Transport injection proves too difficult:

**Raspberry Pi Zero 2 W** plugged into the USB port, running
[WirelessAndroidAutoDongle](https://github.com/nisargjhaveri/WirelessAndroidAutoDongle).
This gets wireless AA working immediately with zero head unit modification. The Pi
acts as a bridge: phone connects to it over Wi-Fi, and it presents itself as a wired
AA device to the head unit via USB. Proven on 2.4 GHz Wi-Fi 4.

Everything learned in this research (AP configuration, Bluetooth profiles, AA protocol)
applies to that build too.
