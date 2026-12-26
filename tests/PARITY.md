# Platform parity

What each platform's build of Satellite does, as the tree shows it today.
Satellite speaks one wire contract ([`docs/contract.md`](../docs/contract.md))
on every platform; what differs is what the host can do with what arrives.
A row changes in the same pull request as the code that changes it.

| Capability | Windows | Linux | macOS |
|---|---|---|---|
| Virtual gamepads | ViGEmBus (Xbox 360, DualShock 4) and HIDMaestro (UMDF2 personas, the DualSense, DualSense Edge and Switch Pro among them) | `/dev/uinput` | Virtual DualShock 4 through `IOHIDUserDevice`, only in a build carrying the `com.apple.developer.hid.virtual.device` entitlement. No such build has shipped: the released `satellite-macos-stub` falls back to an inert backend and answers every controller descriptor `backendUnavailable` |
| Controller audio (the pad's microphone and speaker) | HIDMaestro's composite DualSense and DualShock 4 v2 personas, over the usbip-win2 kernel transport, behind the `controllerAudio` setting | Not available: uinput has no audio endpoint (`src/platform/linux/main.cpp`) | Not available |
| Pointer injection past higher-integrity windows (UIAccess) | Only a signed build installed under Program Files (`docs/PACKAGING.md`, "Windows: code signing and UIAccess"); releases are unsigned today | Not applicable | Not applicable |
| The PC's screen and sound (`hostFeatures.screen`, `screen` and `sound` in the capabilities) | Picture capture & encoding live (`src/platform/windows/screen/`): DXGI Desktop Duplication with WGC hybrid-GPU fallback, GPU HLSL BT.709/HDR→SDR/rotation/cursor conversion, all-GPU encoding (NVIDIA NVENC, AMD AMF, Intel oneVPL/Quick Sync, Media Foundation Hardware MFT, plus built-in Windows Software H.264 MFT fallback), and WASAPI loopback PC sound (`WasapiSoundPort`). A `-dev` build started with `SATELLITE_SCREEN_SOURCE=synthetic` shows a synthetic picture and sound | Screen capture via Wayland `xdg-desktop-portal` ScreenCast + PipeWire (DMA-BUF or `MemFd`/`MemPtr`, persisted `screenRestoreToken`) or X11 MIT-SHM/XDamage/XFixes/XRandR; video encoding via runtime-loaded NVENC, VA-API (AMD/Intel, zero-copy DMA-BUF VPP, Fedora stock-Mesa detection), Vulkan Video probe, and software OpenH264 fallback; sound via runtime-loaded PipeWire (`stream.capture.sink`) or PulseAudio (`@DEFAULT_MONITOR@`). Zero hard link-time dependencies (`dlopen` only). A `-dev` build started with `SATELLITE_SCREEN_SOURCE=synthetic` shows a synthetic picture and sound | Main display through ScreenCaptureKit with VideoToolbox (H.264 and HEVC, software fallback when no hardware encoder is present); system sound through a CoreAudio Process Tap excluding Satellite. A `-dev` build also accepts `SATELLITE_SCREEN_SOURCE=pattern` (a real encoded test pattern) beside `synthetic`. Remains a development platform without virtual controllers |
| Apps in the screen's list, and closing one | Desktop, Steam Big Picture and Playnite (`WinAppsPort`), with gentle close via `steam://close/bigpicture` and `--shutdown` | `desktop` plus Steam Big Picture (SteamOS/Gamescope, native, Flatpak, Snap; scrubs AppImage env; `/proc` watcher; gentle `steam://close/bigpicture` or `SIGTERM`) | `desktop` and Steam when installed; in `-dev` builds `SATELLITE_SCREEN_DEV_APPS` lists additional application bundles with kind `dev`, polite terminate and exit watching |
| Casting the picture | Finds Cast devices, proves device authenticity, starts the Dish receiver, and streams H.264 (capped at 1920×1080 @ 60 fps) and Opus over lean WebRTC (`webrtc-media`) sharing UDP `screenPort` (`src/adapters/cast/`, `src/core/cast/`, `src/net/dtls_transport.cpp`, `src/net/srtp_session.cpp`). Active whenever the host has a picture source | As on Windows | As on Windows |
| Keeping the PC awake while its picture is shown | `PowerCreateRequest` (`PowerRequestDisplayRequired` and `PowerRequestSystemRequired`, `WinKeepAwakePort`) | D-Bus `org.freedesktop.portal.Inhibit` -> `org.freedesktop.ScreenSaver.Inhibit` -> `org.freedesktop.login1.Manager.Inhibit` | `IOPMAssertionCreateWithName` (`kIOPMAssertionTypePreventUserIdleDisplaySleep`) |
| Tray | Yes | libayatana-appindicator when present at build time (with active screen/sound status and Stop item); on tray-less desktops (e.g. vanilla GNOME) or headless builds, a persistent resident D-Bus notification with a Stop action plus `org.freedesktop.portal.Background` `SetStatus` | Yes |
| The tray says which device shows the PC's screen or plays its sound, in the menu and the tooltip, has one item that stops both, and posts a notification when it begins | Yes; a balloon where the toast is refused | Yes: SNI tray menu/tooltip/Stop item + notification when a tray host is present, and a persistent resident D-Bus notification with a Stop action plus `org.freedesktop.portal.Background` `SetStatus` on tray-less desktops or headless builds | Yes |
| Crash reporting (sentry-native) | Crashpad, with `crashpad_wer.dll` for fast-fail crashes, in a release build with a DSN | inproc backend, in a release build with a DSN | Compiled in only where a sentry-native package is found at configure time; the release's macOS job installs none, so the stub ships without it |
| Keyboard injection | Not implemented (`keyboardControl.supported` is false) | Not implemented | Not implemented |

## Deferred

- Muting the Windows PC's own speakers while streaming PC sound to another
  device: whether a muted render endpoint still yields audio to WASAPI loopback
  depends on the sound hardware and driver, so muting has to be verified on real
  machines before enabling it.
- Windows screen picture enhancements deferred to later releases: 10-bit HDR
  output encoding (currently HDR10/scRGB desktops are tonemapped to BT.709 SDR
  on the GPU), multi-monitor picker (currently primary desktop), and virtual
  display creation.
- Showing the PC's screen on Cast devices too old for the Dish receiver, by Cast
  Streaming, the way Chrome mirrors a tab. The receiver says itself when a device
  is too old for it.
- HEVC and AV1 over Cast, and the receiver's `webcodecs-dc` (WebRTC DataChannel / SCTP)
  mode: Cast streams are capped at 1920×1080 @ 60 fps H.264 + Opus over RTP so Satellite
  links no SCTP or WebRTC library.
- An entitled, signed macOS build (Apple's virtual-HID entitlement), without
  which the macOS bundle stays a stub.
- The macOS stub links Homebrew's libsodium, OpenSSL and opus from
  `/opt/homebrew` instead of bundling them, so it starts only on a Mac with
  those formulas installed.
- Function-local statics that still hold state, against CONTRIBUTING's "No
  singletons": `logWriter()` in each platform's `globals.cpp`, the token
  generator in `SessionService`'s `makeRandomToken`, the probe cache in
  `MacHidGamepadAdapter::runtimeAvailable`, the macOS tray's one-time
  bundle-identifier notice and the Windows `installCrashHandler` guard. The
  HTTP servers and the PIN deadlines have an owner since 2.4.0.
- Long-term reference (LTR) frame repair on the screen pipeline: every repair
  that parity cannot rebuild requests a keyframe until LTR prediction is proven
  per decoder on hardware.

## Third-party code built with its own warning policy

No first-party file silences a warning. Two places keep a third party's code
under its own policy, because the code is not this repository's to change:

- `CMakeLists.txt` turns `CMAKE_COMPILE_WARNING_AS_ERROR` off while
  FetchContent builds sentry-native on Linux, and restores it for
  Satellite's targets. The SDK's warnings are upstream's; warnings-as-errors
  stays on for every file this repository owns.
- `vcpkg/ports/sentry-native/fix-usage-runtime.patch` adds
  `-Wno-ignored-attributes` for the SDK's own C++ sources. The patch is
  upstream vcpkg's, copied unchanged into the overlay so the port stays
  comparable with upstream's.
- `lib/` is included as `SYSTEM`, so the vendored headers' warnings are not
  reported against Satellite's translation units; cpp-httplib and
  nlohmann/json are byte-identical to their tags (`lib/VENDORED.md`).
- clang-tidy (`scripts/check-tidy.sh`) checks every translation unit under
  `src/`, `tests/` and `tools/` with the fleet's shared `.clang-tidy`, whose
  header filter covers this repository's headers only: the vendored headers
  in `lib/` and the HIDMaestro and ViGEm SDK headers are not reported, and
  first-party glue around them is held to every check.
