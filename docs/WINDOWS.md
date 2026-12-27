# Satellite on Windows

What `SatelliteSetup.exe` puts on the machine, the switches for an
unattended install, what an upgrade changes, the controller audio settings,
and what uninstalling removes. The build of the installer itself is in
[CONTRIBUTING.md](../CONTRIBUTING.md) ("Cutting a release") and
[PACKAGING.md](PACKAGING.md) ("Windows: code signing and UIAccess").

## What the installer does

Download `SatelliteSetup.exe` from the [releases page](https://github.com/TinkerNorth/satellite/releases) and run it. The installer will:

- Install Satellite to `Program Files\Satellite`
- Create a Start Menu shortcut
- Optionally create a Desktop shortcut
- Optionally set Satellite to start with Windows
- Register in **Settings → Apps → Installed Apps** with an uninstaller
- Detect the ViGEmBus driver and, by default, install the bundled
  v1.22.0 if it's missing or older. That release lays down `ViGEmBus.sys`
  1.21.442.0, which is the file version the installer and the app's driver
  banner compare against; ViGEmBus 1.22.0 is the final upstream release, so
  newer installations are left untouched. The Components page shows the
  detected status before you continue.
- Deploy the HIDMaestro driver (optional-but-default component). It is a
  user-mode UMDF2 driver embedded in the bundled `satellite-hm-helper.exe`;
  deployment is idempotent and needs no reboot. It adds virtual DualSense,
  DualSense Edge and Switch Pro controller types, and covers DualShock 4 / Xbox 360 when
  ViGEmBus is absent. Setup installs no kernel driver for it; the one
  component that does is controller audio, and it installs on first use
  rather than at setup time (see [Controller audio](#controller-audio) below).

## Unattended installs

The installer accepts these switches alongside Inno Setup's standard
`/SILENT` and `/VERYSILENT` (`installer.iss` lists them in its header):

| Switch | Behavior |
|---|---|
| *(none)* / `/VIGEM=auto` | Default. Install the bundled ViGEmBus only if missing or older than the driver it carries, `ViGEmBus.sys` 1.21.442.0. |
| `/VIGEM=bundled` | Force-run the bundled installer regardless of what's already there. |
| `/VIGEM=skip` | Don't touch the driver. Use this on locked-down machines or when ViGEmBus is managed externally. |
| *(none)* / `/HIDMAESTRO=auto` | Default. Deploy/refresh the bundled HIDMaestro driver (idempotent, no reboot) and register the Satellite Controller Broker service. |
| `/HIDMAESTRO=bundled` | The same as `auto`, kept for symmetry with `/VIGEM=`. |
| `/HIDMAESTRO=skip` | Don't touch the HIDMaestro driver, and don't register the broker service (an existing one is removed). |
| `/UPDATECHECK=yes` or `no` | First install only: whether Satellite checks GitHub for new versions. Default `yes`; an attended install asks on its Privacy page. |
| `/CRASHREPORTS=yes` or `no` | First install only: whether Satellite sends crash reports. Default `yes`; an attended install asks on its Privacy page. |
| `/OTA` | Set by the in-app updater: Setup relaunches Satellite through Restart Manager, with no UI. Not for use by hand. |

A reboot is sometimes required on first ViGEmBus install or on an upgrade
over an older ViGEmBus (MSI exit code 3010). The Satellite installer surfaces
this as a "Restart now / later" prompt on the final wizard page. Until you
reboot, virtual-gamepad output may not work even though the driver is
installed. HIDMaestro never needs a reboot.

## Upgrading

Running a newer `SatelliteSetup.exe` over an existing install (or letting
the in-app updater do it) upgrades everything in place:

- The app and web UI are replaced; your config, pairings and the autostart /
  desktop-icon choices are kept.
- **ViGEmBus** is upgraded only if the installed `ViGEmBus.sys` is older than
  the 1.21.442.0 the bundled v1.22.0 carries (compared by file version; the
  installer and the driver are versioned separately upstream). Same or newer
  is left alone.
  An upgrade that replaces a loaded kernel driver can require a restart.
- **HIDMaestro** is re-deployed from the bundled helper every time the
  component is selected. The SDK compares the installed driver's manifest hash
  to the embedded one, so a same-version run is a ~50 ms no-op and a bumped
  pin is a real redeploy. No reboot.
- Component selection follows Inno Setup's memory of your previous install: a
  "Full" install picks up new components (HIDMaestro was added in 2.0.0); a
  "Custom" install keeps exactly the components you picked before, so the new
  driver is not added silently. The dashboard tells you either way.
- The in-app updater runs the installer `/VERYSILENT /NORESTART`, so it never
  reboots the PC by itself. Driver failures are written to the setup log under
  `%TEMP%` instead of raising a dialog nobody is there to dismiss.

The dashboard shows a **driver banner** on Windows: which of the two drivers is
installed, its version against the version this Satellite build bundles, and
whether ViGEmBus is waiting on a restart to finish an upgrade. It stays a small
green strip while everything is current and turns amber or red with the fix as
the action: install the pending Satellite update (which carries both drivers)
or re-run the installer for the running version.

Creating a HIDMaestro virtual device needs administrator rights, and
Satellite itself runs unelevated. Setup therefore registers the bundled
`satellite-hm-helper.exe` as the **Satellite Controller Broker** service
(`SatelliteHmBroker`, LocalSystem, demand-start). Satellite reaches the
broker over a named pipe as soon as it starts, and again after the dashboard
installs the driver, so the first HIDMaestro controller finds the connection
ready; the broker creates the device and hands the shared-memory handles
back, and no elevation prompt appears, whether or not anyone is at the PC.
The service starts on that first connection (Windows' named-pipe service
trigger, or Satellite starting it directly, which setup permits), stays up
while Satellite is connected, and exits after five idle minutes once Satellite
has gone. The broker admits only interactive logons and only the installed
`satellite.exe` beside it; Satellite in turn accepts the pipe only when its
server is the registered service's process. If the service is missing
(installed with `/HIDMAESTRO=skip`, or removed by hand), Satellite falls back
to spawning the helper elevated for the session when a HIDMaestro controller
connects, which is the one case that still shows a UAC prompt. ViGEm-only
sessions never show one. Signed releases
additionally carry Windows' UIAccess accessibility flag, so touchpad-as-mouse
input keeps reaching the foreground window after a game exits; this requires
the default `Program Files\Satellite` install.

## Controller audio

A real DualSense (or DualShock 4 v2) is not only a gamepad: it is also a USB
audio device, presenting Windows a speaker/headset output and a headset
microphone input. Satellite emulates those endpoints too, so a game's chat
audio reaches the player's headset on the client device and the client's
microphone is recorded on the PC from the pad's own mic endpoint. The
DualSense mute button and its mute lamp work end to end.

Windows names those endpoints after the persona's USB product string, so which
device to pick in the sound mixer depends on the pad Satellite created. The
DualSense composite reports "DualSense Wireless Controller" and appears as
`Speakers (DualSense Wireless Controller)` and `Headset Microphone (DualSense
Wireless Controller)`. The DualShock 4 v2 composite reports plain "Wireless
Controller"; its output terminal is a headset rather than a speaker, so the
leading noun may differ: look for the product string, not the prefix.

This is the one part of Satellite that is not user-mode. HIDMaestro serves an
audio-carrying ("composite") controller over a bundled, WHLK-certified
usbip-win2 kernel USB transport, which HIDMaestro installs the **first time**
such a controller is created, not at setup time, and never for an input-only
pad. Everything else, including every controller type without audio endpoints,
stays on the user-mode UMDF2 path described above.

Controller audio is five settings, all under **Settings → Controller audio** in
the dashboard, all persisted in `config.json`, and all on by default:

| Setting | What it gates | Applies |
|---|---|---|
| `controllerAudio` | Whether an audio-carrying persona is created at all, and so whether the kernel transport is ever installed | Next controller connected |
| `controllerAudioMic` | The client's microphone reaching the pad's mic endpoint | Immediately |
| `controllerAudioSpeaker` | The pad's speaker output reaching the client | Immediately |
| `controllerAudioHaptics` | The DualSense HD-haptics lanes reaching the client, as the waveform or reduced to rumble | Immediately |
| `controllerAudioKeepDefaultDevice` | Whether Satellite puts the previous default playback device back after the pad's endpoint appears | Next controller connected |

The master switch is the one with teeth: with `controllerAudio` off, Satellite
only ever creates input-only personas, so the kernel transport is never
installed. It applies to the next controller connected; a pad already carrying
audio keeps it until it is reconnected.

The three lane switches gate the wire, not the persona. HIDMaestro has no
mic-only audio function, every composite profile it ships declares both an
input and an output streaming interface, so "microphone without speaker"
cannot be expressed at the persona level at all. Both Windows endpoints
therefore keep existing either way and only the network traffic stops, which is
also why these reach a stream that is already playing: nothing has to be
replugged for them to take effect. Turning them all off is not the same as
`controllerAudio` off, which declines the persona and with it the kernel
transport.

`controllerAudioHaptics` covers channels 3/4 of the DualSense's output
stream, the two voice-coil actuators. A DualSense game authors its vibration
as audio on those lanes; titles built on Sony's own pad library use nothing
else, so a pad receiving only HID motor bytes never rumbles in them. A client
that can play the waveform into its own DualSense receives it as such; any
other client receives each 20 ms window reduced to motor strength on the
ordinary rumble path, mixed with the game's HID rumble. The switch stops both
at once. The DualShock 4 v2 audio function has no haptics lanes, so this only
ever applies to a DualSense.

`controllerAudioKeepDefaultDevice` is there because Windows promotes a newly
arrived endpoint to the default playback device: an endpoint with no persisted
`Level` value lands in the "newest device" bucket, where USB bus type and
Speakers form factor both rank at the top ([default audio endpoint
selection](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/default-audio-endpoint-selection)).
That, and not the feature itself, is what makes controller audio look like it
forwards everything: every sound on the desktop is being rendered into the
pad's endpoint. With this on, Satellite puts the previous default back
afterwards; turn it off to let the pad become the default the way Windows
intended. The PC's own sound reaches a device only through another switch,
*Allow screen and sound*, which is off until you turn it on.

A key missing from `config.json` reads as its default, so a config written
before the switch was split keeps behaving exactly as it did. The live state
is published two ways: `GET /api/server/capabilities` reports `audio` per
backend, and additively a top-level `controllerAudio` object whose `enabled` /
`mic` / `speaker` / `hapticAudio` say what will actually flow; `GET /api/status`
carries all five settings.

## Screen capture and video encoding

Satellite captures the primary Windows desktop directly on the GPU and encodes
H.264 or HEVC into the screen media lane (`UDP 9880` by default). All system and
driver libraries (`d3d11.dll`, `dxgi.dll`, `d3dcompiler_47.dll`,
`nvEncodeAPI64.dll`, `amfrt64.dll`, `mfplat.dll`, `cfgmgr32.dll`, and Intel's
DriverStore oneVPL runtime) are loaded by full path from `System32` or the
adapter's verified DriverStore registration — never from `PATH` or the current
working directory.

### Capture, colour conversion, and HDR

- **Primary capture:** DXGI Desktop Duplication (`IDXGIOutput5::DuplicateOutput1`
  with `IDXGIOutput1::DuplicateOutput` fallback), zero CPU readback, with
  hardware cursor shape compositing (colour, masked-colour, and monochrome) and
  0° / 90° / 180° / 270° display rotation.
- **Hybrid-GPU / virtual display fallback:** When Desktop Duplication reports
  `DXGI_ERROR_UNSUPPORTED`, Satellite automatically switches to
  `Windows.Graphics.Capture` (WGC) on the same D3D11 device.
- **GPU colour & HDR→SDR pass:** Custom HLSL pixel shaders convert BGRA8 SDR,
  HDR10 (`R10G10B10A2_UNORM` PQ BT.2020), and scRGB (`R16G16B16A16_FLOAT`) into
  BT.709 limited-range NV12 with aspect-fit letterboxing/pillarboxing (`Y=16`,
  `U=V=128`) and MPEG-2 / H.264 type-0 chroma siting.
- **Secure desktop & UAC:** When Windows switches to the lock screen or a UAC
  prompt (`E_ACCESSDENIED`), capture pauses cleanly, signals viewers that the
  screen is temporarily blocked, and resumes automatically once the desktop
  returns.

### Encoder selection and vendor settings

Satellite selects the best encoder on the adapter that owns the primary display
(zero-copy D3D11 NV12). If that adapter has no hardware encoder, Satellite checks
other hardware GPUs in the PC (cross-adapter NV12 transfer), and falls back to
Windows' built-in software H.264 encoder when no hardware encoder is available
(such as basic display adapters or virtual machines). Every emitted keyframe is
verified to advertise zero picture reordering (`max_num_reorder_frames = 0`) and
zero filler NALUs so still frames stay compact.

| Backend | Target GPUs / Runtime | Min driver / version | Codecs | Low-latency & rate-control profile | Dynamic bitrate & `onLeftOut` |
|---|---|---|---|---|---|
| **NVIDIA NVENC** (`nvEncodeAPI64.dll`) | NVIDIA GeForce / RTX / Quadro (`0x10DE`) | Driver 471.41+ (NVENC API 11.1) | H.264, HEVC | Preset P1 + `ULTRA_LOW_LATENCY`, CBR, 1-frame VBV, `frameIntervalP=1` (0 B-frames), infinite GOP, `zeroReorderDelay=1`, `repeatSPSPPS=1`, `enableFillerDataInsertion=0`, `maxNumRefFrames=1`, BT.709 limited VUI | `NvEncReconfigureEncoder` (`resetEncoder=0`, `forceIDR=0`); NVENC with CBR/no-skip never drops frames silently |
| **AMD AMF** (`amfrt64.dll`) | AMD Radeon / Ryzen iGPU (`0x1002`) | AMF runtime 1.4.24.0+ | H.264, HEVC | `USAGE_ULTRA_LOW_LATENCY`, `QUALITY_PRESET_SPEED`, CBR, 1-frame VBV, 0 B-frames, `LOWLATENCY_MODE=true`, `FILLER_DATA_ENABLE=false`, `RATE_CONTROL_SKIP_FRAME_ENABLE=false`, `MAX_NUM_REFRAMES=1`, infinite GOP, IDR-aligned headers, BT.709 limited | Dynamic `TargetBitrate`/`PeakBitrate`/`VBVBufferSize` without reset; frame skip disabled |
| **Intel oneVPL / Quick Sync** (DriverStore `libmfx64-gen.dll` / `libmfxhw64.dll`) | Intel Arc, Xe, UHD / Iris (`0x8086`), bound by exact adapter LUID | Windows Intel Graphics DCH driver (DriverStore registered) | H.264, HEVC | `LowPower=ON` (auto-falls back to `OFF` if unsupported), `AsyncDepth=1`, `BEST_SPEED`, `GopRefDist=1` (0 B-frames), `NumRefFrame=1`, CBR + `BRCParamMultiplier`, `SkipFrame=NO_SKIP`, `RepeatPPS=ON`, `GPB=OFF`, `BitstreamRestriction=ON`, `LowDelayHrd=ON`, `GAME_STREAMING`, BT.709 limited | `MFXVideoENCODE_Reset` on bitrate change; `SkipFrame=NO_SKIP` keeps reference chain intact |
| **Media Foundation Hardware MFT** (`mfplat.dll`) | Qualcomm Adreno (ARM64) and any GPU exposing a D3D11 hardware MFT | Windows 10/11 Media Foundation + vendor MFT | H.264, HEVC | `IMFDXGIDeviceManager` zero-copy D3D11 NV12, `AVLowLatencyMode=true`, CBR, 1-frame buffer, `DefaultBPictureCount=0`, `QualityVsSpeed=0`, sync & async MFT event loop, BT.709 limited + Annex-B VUI/filler sanitizer | Live `AVEncCommonMeanBitRate` update via `ICodecAPI`; empty outputs surfaced explicitly |
| **Windows Software H.264 MFT** (`CLSID_CMSH264EncoderMFT`) | Built-in calm fallback on any Windows 10/11 PC / VM without hardware encode | Built into Windows 10/11 (`mfplat.dll`) | H.264 | Reusable NV12 staging readback, `AVLowLatencyMode=true`, CBR, 0 B-frames, `QualityVsSpeed=0`, Annex-B VUI/filler sanitizer | Live `AVEncCommonMeanBitRate` update; tagged `(software)` in `Check now` / dashboard |

### Virtual display driver, broker, and physical monitor blanking

Satellite includes a clean-room `IddCx` 1.9/1.10 UMDF2 virtual display driver
(`drivers/vdisplay/SatelliteVDisplay.dll`) paired with a native C++20 demand-start
LocalSystem broker (`helper/vdisplay-broker/satellite-vdisplay-broker.exe`) connected over
unnamed lock-free shared-memory sections (`VDisplayControlBlock`, 8-slot SPSC
`VDisplayAuRing`, `VDisplayCursorSection`). When `Display strategy` is `Auto (recommended)`,
Satellite prefers `Virtual display (in-driver)` on Windows 11 22H2+ when the driver is
installed and healthy, falls back to `Virtual display (capture)` (capture-only or signed
third-party `SudoVDA` / `MttVDD`), and finally to `Physical monitor`.

Enabling **Blank physical monitors** requires a live virtual display delivering frames and
is protected by four layers: driver handle-close and broker PID-exit watchdogs, an atomic
pre-change `display_topology_journal.json` replayed on crash/reboot, the instant
`Ctrl+Alt+Shift+R` escape hotkey plus **Restore physical displays** in the tray and
Dashboard, and a 15-second confirmation rollback dialog.

### Owner hardware verification checklist (`Check now`)

Use **Check now** in the Dashboard (`POST /api/screen/selftest`) to verify a
Windows host before streaming:

1. **Capabilities & encoder probe:** Confirm `Check now` reports `supported: true`,
   names the expected GPU and backend tag (e.g. `NVIDIA GeForce ... (NVENC)`,
   `AMD Radeon ... (AMF)`, `Intel ... (Quick Sync)`, `Qualcomm ... (Media
   Foundation)`, or `Windows H.264 (software)` on a VM/basic adapter), and lists
   H.264 / HEVC with the display resolution and refresh rate.
2. **Driver version check:** If `Check now` reports a driver-too-old message
   (NVIDIA < 471.41 or AMD AMF < 1.4.24.0), update the GPU driver and run
   **Check now** again.
3. **SDR & HDR desktop:** Toggle Windows **Use HDR** on and off while streaming;
   verify SDR desktop colours remain crisp and HDR content tonemaps smoothly
   without blown highlights or crushed blacks.
4. **Display rotation & aspect fit:** Rotate the display to 90° / 180° / 270° and
   verify the viewer receives an upright, aspect-fitted image with clean black
   bars.
5. **Hardware cursors:** Move over text (monochrome I-beam), standard arrow
   (colour), and inverted/masked cursor shapes and verify the cursor renders at
   the exact hotspot.
6. **UAC / Lock screen recovery:** Trigger a UAC prompt or press `Win+L`, confirm
   the stream pauses cleanly without dropping the session, and resumes as soon as
   the desktop returns.
7. **Still screen & slow viewer:** Leave the desktop completely idle and verify
   bitrate drops sharply (compact still frames, zero filler bloat); verify
   smooth pacing when the viewer reports `BEHIND`.

## PC sound, apps and keep-awake

When screen viewing is enabled, Satellite on Windows provides three host
adapters alongside the media socket:

- **PC sound (`WasapiSoundPort`)**: captures the default Windows playback
  device (`eRender`, `eConsole`) through event-driven shared-mode WASAPI
  loopback on an MMCSS `"Pro Audio"` thread, downmixes mono and surround
  (5.1 / 7.1, ITU-R BS.775) to stereo float32, resamples to 48 kHz and delivers
  5 ms (`240`-frame) blocks to the Opus feed. Satellite's own HIDMaestro
  virtual pad endpoints are skipped via their PnP parent chain so desktop audio
  is never mirrored from a virtual controller. Default-device switches and
  format changes are followed through `IMMNotificationClient`. The PC's own
  speakers keep playing; muting them while streaming is deferred (see
  [PARITY.md](../tests/PARITY.md)).
- **Apps (`WinAppsPort`)**: offers Desktop (always running), Steam Big Picture
  and Playnite when detected, watching changes through `SetWinEventHook`,
  process handles and a 5 s watchdog backstop. App names, window titles and
  install paths are never logged.
  - **Steam Big Picture**: detected from `HKCU\Software\Valve\Steam\SteamPath`,
    launched and brought forward with `steam://open/bigpicture`, asked to close
    with `steam://close/bigpicture`. Running means a top-level `SDL_app` window
    owned by `steamwebhelper.exe` under Steam's folder whose title matches
    `Steam Big Picture Mode` (or `SP_WindowTitle_BigPicture` read from
    `steamui\localization\steamui_<lang>-json.js`) or whose rectangle covers a
    monitor; a hidden window still counts behind a game. Entering is confirmed
    after 750 ms and leaving after 2.5 s.
  - **Playnite**: detected from a running Playnite process, the registered
    `Playnite` URI handler, the Uninstall registry or `%LOCALAPPDATA%\Playnite`.
    Launched with `Playnite.FullscreenApp.exe --startfullscreen --hidesplashscreen --nolibupdate`,
    reported running while `Playnite.FullscreenApp.exe` is alive, and asked to
    close with `--shutdown`.
- **Keep-awake (`WinKeepAwakePort`)**: holds `PowerRequestDisplayRequired` and
  `PowerRequestSystemRequired` via `PowerCreateRequest` while a picture is
  shown and clears both when viewing stops.
- **Media socket (`UdpMediaSocket`)**: uses runtime-probed `UDP_SEND_MSG_SIZE`
  (Windows USO via `WSASendMsg`) for runs of equal-size datagrams with
  automatic fallback to plain `sendto`, and runtime-loaded System32
  `qwave.dll` (`QOSAddSocketToFlow` with `QOSTrafficTypeAudioVideo`, marking
  CS5 / DSCP 40) per proven viewer address on the control thread. If the qWAVE
  service is absent, datagrams are sent unmarked and a single notice is logged.

### Real-PC verification checklist

The Steam, Playnite, WASAPI loopback, qWAVE and USO paths cannot be executed on
non-Windows build hosts. Verify these first on a real Windows 10/11 machine:

1. **Sound output and hot-switch**: open **Settings → Screen and sound** and
   confirm `Sound` shows `Ready` with the default playback device's friendly
   name (or `No sound output` when all outputs are disabled). Switch the
   Windows default playback device to headphones and back while streaming;
   confirm audio follows without restarting the stream and silence sends no
   audio packets. Test with a 44.1 kHz, 48 kHz, 96 kHz and 5.1/7.1 output
   format, and verify a composite HIDMaestro pad endpoint is ignored.
2. **Steam Big Picture**: confirm Steam Big Picture appears as `Found` when
   Steam is installed. Launch it from a Dish client (`steam://open/bigpicture`),
   verify it transitions to `running` after ~750 ms, launch a game so Big
   Picture hides behind it and confirm it stays `running`, test with a
   non-English Steam UI language to confirm `SP_WindowTitle_BigPicture`
   parsing, and close it (`steam://close/bigpicture`) to verify it exits after
   ~2.5 s without killing Steam.
3. **Playnite**: confirm Playnite appears as `Found` across standard and
   portable installs, launches in fullscreen with splash and library update
   suppressed, stays `running` while `Playnite.FullscreenApp.exe` lives (and
   not when only `Playnite.DesktopApp.exe` runs), and closes cleanly via
   `--shutdown`.
4. **Concurrent apps and privacy**: run Steam Big Picture and Playnite at the
   same time and verify both report `running` independently; inspect
   `%LOCALAPPDATA%\TinkerNorth\Satellite\logs\` and `GET /api/diagnostics` to
   confirm no audio device name, app name, window title or install path appears.
5. **Keep-awake and socket marking**: run `powercfg /requests` while a picture
   is shown (confirm `DISPLAY` and `SYSTEM` requests for `satellite.exe`) and
   after stopping (confirm both clear). On a LAN capture, confirm USO coalescing
   delivers frames cleanly and qWAVE marks outgoing packets CS5 (DSCP 40) when
   the `QWAVE` service is running.

## Uninstalling

Use **Settings → Apps → Installed Apps → Satellite → Uninstall**, or run
the uninstaller from the Start Menu. The uninstaller will:

- Stop `satellite.exe` if it's running.
- Remove the Windows Firewall rules the installer added (UDP input 9876,
  screen and sound 9880, discovery 9879, mDNS 5353, HTTPS client API 9443),
  plus the stale "Satellite HTTP" (TCP 9877; the admin server binds loopback,
  so no rule is added anymore) and "Satellite Pairing" (TCP 9878) rules if an
  older install left them behind.
- Delete the program files, Start Menu and Desktop shortcuts, and the
  HKCU "Run at login" registry entry.
- Ask whether to also uninstall the ViGEmBus driver. The default is
  No, because other apps (DS4Windows, BetterJoy, MoonDeck-Buddy, etc.)
  commonly share it and removing it would break them silently.
- Ask the same, separately, for the HIDMaestro driver (other HIDMaestro
  consumers such as PadForge may share it; default No).

User configuration (`%APPDATA%\satellite\config.json` and the pairing
keyfile) is left in place, so a reinstall preserves your paired
clients. Delete that folder by hand if you want a clean wipe.

The uninstaller accepts `/REMOVEVIGEM=` and `/REMOVEHIDMAESTRO=` switches
alongside Inno Setup's standard `/SILENT`:

| Switch | Behavior |
|---|---|
| *(none)* / `/REMOVEVIGEM=auto` | Default. Prompt the user; on `/SILENT` uninstall, do not touch the driver. |
| `/REMOVEVIGEM=yes` | Always uninstall the ViGEmBus driver as part of removing Satellite. |
| `/REMOVEVIGEM=no` | Never uninstall the ViGEmBus driver. Suppresses the prompt. |
| *(none)* / `/REMOVEHIDMAESTRO=auto` | Default. Prompt the user; on `/SILENT` uninstall, do not touch the driver. |
| `/REMOVEHIDMAESTRO=yes` | Always remove the HIDMaestro driver as part of removing Satellite. |
| `/REMOVEHIDMAESTRO=no` | Never remove the HIDMaestro driver. Suppresses the prompt. |
