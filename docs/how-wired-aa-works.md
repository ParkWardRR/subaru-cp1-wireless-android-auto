# How Wired Android Auto Works Inside the CP1

This document explains what happens inside the head unit when you plug your phone
in with a USB cable and use Android Auto. Understanding this is essential because
the wireless AA project reuses almost all of it — only the "how bytes get from the
phone to the head unit" part changes.

All of this was determined by static analysis and Ghidra decompilation of
`androidauto_ps` and its libraries from firmware `Version13(RC2304)_F31BMM151-680`.
The binary is stripped (no debug symbols), but dynamic symbol names and leaked
source paths reveal the full structure.

## One process does everything

Unlike CarPlay (which splits into two processes — `carplayd` for the protocol and
`carplay_ps` for HMI integration), Android Auto runs as a single binary:

**`androidauto_ps`** (3.7 MB, x86_64 ELF, stripped)

This one process simultaneously:
1. Acts as a **service stub** on the head unit's internal IPC bus
2. Hosts the **Google AA protocol** receiver (`GalReceiver`)
3. Owns the **media pipelines** (video decoding, audio playback, touch input)
4. Owns the **USB transport** (reading/writing bytes over the USB cable)

Source paths leaked in the binary reveal the original project structure:

```
.../androidauto/androidauto/androidautoservice/
├── application/   CAndroidautoMain.cpp, androidauto.cpp
├── accessor/      CAndroidautoAccessor*.cpp, CWaylandHandler.cpp
├── control/       CAndroidauto{Control,UsbControl,ScreenControl,AudioControl,BtControl,...}.cpp
├── combination/   CAndroidautoCombination.cpp
├── interface/     CAndroidautoTimer.cpp
├── service/       *_user.cc (ServiceFacade stubs, auto-generated)
└── (via androidauto_process_main/) androidauto_process_main.cpp
```

## The full data path

Here is what happens when your phone sends a video frame to the head unit:

```
┌──────────────────────────────────────────────────────────────────┐
│  Your phone (USB cable)                                          │
│  Sends H.264 video + audio + touch data via USB Accessory mode   │
└──────────────────────┬───────────────────────────────────────────┘
                       │  USB bulk IN/OUT endpoints
                       ▼
┌──────────────────────────────────────────────────────────────────┐
│  libaoap.so (119 KB) — USB Android Open Accessory Protocol       │
│  Functions: aoap_connect(), aoap_read1(), aoap_write1()          │
│  Uses libusb + libudev to find and talk to the phone             │
└──────────────────────┬───────────────────────────────────────────┘
                       │  raw bytes
                       ▼
┌──────────────────────────────────────────────────────────────────┐
│  libaauto-aoap-transport.so (27 KB) — Transport layer            │
│  Class: AoapTransport (implements Transport interface)           │
│  Methods: read(), write(), abortReads()                          │
│  Wraps libaoap's USB I/O into the Transport interface            │
└──────────────────────┬───────────────────────────────────────────┘
                       │  Transport::read() / write()
                       ▼
┌──────────────────────────────────────────────────────────────────┐
│  libaauto-receiver.so (1.9 MB) — Google GAL protocol             │
│                                                                   │
│  GalReceiver — the core protocol engine                          │
│  ├── queueIncoming(void* data, ulong len)  ← Transport feeds    │
│  ├── SslWrapper (TLS encryption, OpenSSL 1.0.2d)                │
│  ├── ChannelManager (frame assembly/disassembly)                 │
│  └── MessageRouter → ProtocolEndpoint subclasses:                │
│       VideoSink, AudioSink, AudioSource, InputSource,            │
│       BluetoothEndpoint, PhoneStatusEndpoint,                    │
│       NavigationStatusEndpoint, MediaPlaybackStatusEndpoint, ... │
│                                                                   │
│  Threads: GalReaderThread, GalWriterThread, WorkQueueThread      │
└──────────┬────────────────────┬───────────────────────────────────┘
           │                    │
    video frames          audio + control
           ▼                    ▼
┌─────────────────────┐  ┌─────────────────────────────┐
│ libaauto-gstreamer.so│  │ libaauto-alsa.so (104 KB)   │
│ (87 KB)              │  │ AlsaAudioSink (media)       │
│ GstreamerVideoSink   │  │ AlsaAudioSink (guidance)    │
│ H.264 → screen       │  │ AlsaAudioSource (mic)       │
└─────────┬────────────┘  └─────────────────────────────┘
          │
          ▼
┌──────────────────────────────────┐
│ Weston compositor + HMI          │
│ Wayland surface-id=5634          │
│ Touch input on same surface      │
│ ViewManager / SWF views          │
│ VIEW_MODE_ANDROIDAUTO*           │
└──────────────────────────────────┘
```

## Libraries

| Library | Size | What it does |
|---------|------|--------------|
| `androidauto_ps` | 3.7 MB | Main binary — orchestrates everything |
| `libaauto-receiver.so` | 1.9 MB | Google's AA protocol: TLS, protobuf, channel management |
| `libaauto-aoap-transport.so` | 27 KB | Bridges USB I/O to the Transport interface |
| `libaoap.so` | 119 KB | Low-level USB Android Open Accessory Protocol (libusb) |
| `libaauto-gstreamer.so` | 87 KB | Video decode pipeline (Intel MFX hardware decoder) |
| `libaauto-alsa.so` | 104 KB | Audio playback and microphone capture |
| `libaauto-wl-touch.so` | — | Wayland touch/keyboard input ("wl" = Wayland, not wireless) |
| `libaauto-common.so` | 10 KB | Shared logging (DLT diagnostic log) |
| `libaauto-developers-auth.so` | 12 KB | Embedded Google TLS certificates |
| `libaauto-fs-auth.so` | 16 KB | Filesystem-based TLS certificates (alternative path) |
| `libAndroidAutoServicesvcontainer.so` | 1.9 MB | HMI service stub (IPC to the touchscreen UI) |

## Video pipeline

The exact GStreamer pipeline (extracted from config strings in `libaauto-gstreamer.so`):

```
mfxdecode live-mode=true ! video/x-raw(memory:DMABuf),format=BGRA ! waylandsink sync=false qos=false use-subsurface=false surface-id=5634
```

Breaking this down:

| Element | What it does |
|---------|--------------|
| `mfxdecode` | Intel Media SDK hardware H.264 decoder. Uses the GPU, not the CPU. |
| `live-mode=true` | Optimized for real-time streams (low latency, no buffering) |
| `video/x-raw(memory:DMABuf),format=BGRA` | Decoded frames stay in GPU memory (DMABuf = Direct Memory Access Buffer). No CPU copy needed. |
| `waylandsink` | Sends frames to the Weston compositor for display |
| `sync=false qos=false` | Don't try to synchronize to a clock — just display frames as fast as they arrive |
| `surface-id=5634` | Renders to Wayland surface 5634 (the AA display area) |

The video codec is H.264 Baseline Profile (`MEDIA_CODEC_VIDEO_H264_BP`).

The `first-videoframe-rendered` GStreamer signal triggers
`playbackFirstFrameRenderedCallback` — this is how the head unit knows AA video
is actually displaying.

## Audio pipeline

Audio uses ALSA (the standard Linux audio system) with three separate streams:

| Stream | Config | Sample rate | Use |
|--------|--------|-------------|-----|
| Media | `AlsaAudioSink` | 48 kHz stereo PCM | Music, podcasts, phone call audio |
| Guidance | `AlsaAudioSink` | 16 kHz mono | Navigation turn-by-turn voice |
| Microphone | `AlsaAudioSource` | 16 kHz mono | Voice input (Google Assistant, calls) |

Audio focus is coordinated with the head unit's other audio sources (FM radio,
Bluetooth audio, etc.) via `Controller::setAudioFocus` with `AudioFocusStateType`.

## Touch input

Touch events are captured from the Wayland display server:

- `WaylandInputSource` (from `libaauto-wl-touch.so`) registers as a Wayland seat
- Touchscreen resolution: `800x480` or `800x450` (from config)
- Touch input shares the video surface: `wl-touch-share-surface 1`, `wl-touch-surface-id 5634`
- Hardware buttons (rotary knob, etc.) are mapped to AA keycodes via `KeycodeSource`

## IPC: how androidauto_ps talks to the rest of the head unit

The head unit's processes communicate through **`/dev/service_bus`** — a Denso
kernel module (`lib/modules/denso/service_bus.ko`, 113 KB). This is **not D-Bus**
(though D-Bus also exists on the system for other daemons).

The IPC framework is ADIT's proprietary `nativesc` / `libservice_container` /
`libEventManager` stack:

| Concept | What it does |
|---------|--------------|
| `sc::ServiceFacade` | Client-side API for sending/receiving messages |
| `sc::BaseService::OnMessage` | Server-side message handler |
| `AFW::CEventManager` | In-process event dispatch |
| `boost::signals2` | Typed publish/subscribe between control objects |

`androidauto_ps` registers as `ivi.app_srv_tel.androidauto` on the **KP-Bus**
(from the component manifest at `usr/etc/component_manifests/androidauto.xml`).

### How the screen knows AA is connected

The HMI (the touchscreen UI) learns about Android Auto's state through published
service-bus events:

| Event | Fields | Purpose |
|-------|--------|---------|
| `AndroidAutoServiceService::_State` | `(ConnectionState, VideoState, AudioState, string)` | Main state — HMI switches to AA screen when this says "connected" |
| `_DispStatus` | — | Display status updates |
| `_NotifyAndroidAutoDeviceConnection` | — | Device connection notifications |

The HMI SWF views at `hmi_contents/VIEW_MODE_ANDROIDAUTO*` read these events
and show/hide the Android Auto screen accordingly.

### Services that androidauto_ps talks to

Generated service stubs (from `*_user.cc` files in the binary) show which other
head unit services AA interacts with:

| Service | Why AA talks to it |
|---------|--------------------|
| `ConnectionService` | Bluetooth device arbitration (`ConnectProhibit*` pattern) |
| `NaviService` | Navigation data exchange |
| `LocService` | GPS location feed |
| `TelephoneService` | Phone call state |
| `CarplayService` | Coordinate with CarPlay (don't run both at once) |
| `ModeMediator` | Audio source routing |
| `PopupService` | Display notification popups |
| `VolumeManagement` | Volume control |
| `VehicleInformation` | Ignition state, vehicle speed |
| `VoiceRecognition` | Microphone access |
| `BluetoothAudioDevice` | BT audio player coordination |

## USB connection state machine

When a phone is plugged in, `CAndroidautoUsbControl` runs a state machine:

```
EnterDisconnectedState           (waiting for phone)
    → EnterAapConnectingState    (phone detected on USB)
    → EnterStartAoapModeState    (switching phone to Accessory mode)
    → EnterSwitchingAoapModeState
    → EnterGalReceiverConnectingState  (starting the protocol)
    → EnterConnectedState        (AA is active)

On disconnect:
    → EnterDisconnectingState
    → EnterDisconnectedState
```

The state machine also tracks coexistence with CarPlay:
`carplayConnected` / `aoapConnected` / `usbDeviceInUse` flags prevent conflicts.

## Configuration

| Path | Format | Contents |
|------|--------|----------|
| `/usr/etc/tel/androidauto/androidauto_ps.config` | Poco XML | Main config: audio channels, sample rates, video resolution, surface IDs |
| `/usr/etc/component_manifests/androidauto.xml` | XML | KP-Bus service registration |
| `/tmp/androidauto/coverart` | — | Album art exchange directory |
| `/tmp/naviImage` | — | Navigation map snapshot socket |
| `/tmp/loc` | — | GPS location feed socket |

## Diagnostic logging

`androidauto_ps` uses DLT (Diagnostic Log and Trace, an AUTOSAR standard) with
these contexts:

| DLT context | What it logs |
|-------------|--------------|
| `aauto_common` | General lifecycle events |
| `aauto_receiver` | GalReceiver protocol events (channel open/close, protobuf messages) |
| `aauto_transport` | Transport read/write, USB state changes |
| `aauto_authentication` | TLS handshake, certificate loading |

## Why this matters for wireless AA

The key takeaway: **the protocol layer (`GalReceiver`) is completely separate from
the transport layer (`AoapTransport`).** GalReceiver doesn't know it's reading from
USB. It just calls `Transport::read()` and receives bytes. If we give it a different
Transport that reads from a Wi-Fi TCP socket instead of USB, everything downstream
(TLS, protobuf, video decoding, audio playback, touch input, HMI integration) works
unchanged.

This is why the wireless AA plan focuses on a single point of modification: replace
the Transport. See [transport-injection.md](transport-injection.md) for how.
