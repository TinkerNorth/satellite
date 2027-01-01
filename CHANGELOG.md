# Changelog

All notable connection-model and protocol changes are recorded here.
The protocol itself is specified in [`docs/contract.md`](docs/contract.md).

## [Unreleased]

Protocol 6 begins here. This build settles sessions at it and streams the PC's
screen and sound across Windows, Linux, and macOS, with dashboard and tray
controls, app launching, and Google Cast WebRTC streaming wired in. Sessions
settled at protocol 1 to 5 are unchanged.

### Added

- **Windows screen capture and all-GPU video encoding:** captures the primary
  desktop on the GPU via DXGI Desktop Duplication (with `Windows.Graphics.Capture`
  fallback on hybrid/virtual displays), converts SDR, HDR10, and scRGB frames
  with rotation, aspect-fit scaling, and hardware cursor compositing in custom
  HLSL shaders, and encodes H.264 or HEVC directly through NVIDIA NVENC, AMD AMF,
  Intel Quick Sync / oneVPL, Media Foundation hardware encoders (including
  Qualcomm Adreno on ARM64), or Windows' built-in software H.264 encoder when no
  hardware encoder is present.
- **The screen grant:** a protocol 6 session can ask for `hostFeatures.screen`, and
  the answer says whether it is granted or why not. The capabilities and catalog
  responses list `screen` and `sound`.
- **Allow screen and sound** (`allowScreen`), in the settings and every tray menu, off
  until you turn it on. Turning it either way reaches connected clients at once. Where
  Satellite cannot show the screen it stays off.
- **Settings, Screen and sound:** the switch, the apps Satellite looks for and whether it
  found them, and what this PC can do. A screen or a sound that cannot be had says why and
  what to do about it, in one line. **Check now** captures, encodes, listens and tries the
  screen port for a moment, sends nothing, and says what worked with its figures.
- **Dashboard, Screen:** while an app is in use or a device has the screen or the sound, the
  app, where each of the two is, the picture's size, frames, bitrate and loss as they are
  now, and **Stop**. A paired device that may see the screen has a `Screen` chip, and says
  beside **Disconnect** what a disconnect would stop.
- **The tray says when a device shows the PC's screen or plays its sound:** the menu and
  the tooltip name the device, one item stops both everywhere, and a notification says when
  it begins. These lines are in the PC's language. The tooltip names the screen port too.
- **The screen port** (`screenPort`, UDP 9880 by default), next to the UDP port in
  the settings. It is open only while the screen is allowed and this PC can show it.
  A port that Satellite or another program already uses is refused, and the settings say
  which of the two. The Windows installer adds a firewall rule for it, "Satellite Screen".
- **The media lane:** the picture and the sound as sealed UDP, each stream under keys
  of its own, with parity against loss, multi-burst pacing on large flights, and a
  bitrate and queue-wait controller that follows the path. A stream goes only to an
  address that answered a probe. Without reports from the viewer no frame is sent, and
  a viewer whose decoder is slower gets as many as it can show.
- When the device that plays the PC's sound disconnects, the sound stops. It starts on
  another device only when somebody asks for it there.
- **The screen API:** `GET` and `POST /api/screen`, `DELETE /api/screen/apps/{id}`
  and `GET /api/screen/targets` for paired devices with the grant; `GET /api/screen`,
  `POST /api/screen/stop`, `POST /api/screen/selftest`, a `screen` event and screen
  counters in `/api/debug` for the operator.
- Closing an app asks it and leaves the picture on until the app has gone, so what
  it asks before it closes can be seen and answered.
- A development build started with `SATELLITE_SCREEN_SOURCE=synthetic` shows a
  synthetic picture and sound, for clients to be tested against.
- **macOS screen, sound, apps and keep-awake (development platform):** ScreenCaptureKit
  display capture with VideoToolbox H.264/HEVC encoding (including low-latency
  no-reorder parameter sets and software fallback when no hardware encoder exists),
  CoreAudio Process Tap system audio excluding Satellite, `desktop` and Steam app
  discovery (plus `-dev`-only `SATELLITE_SCREEN_SOURCE=pattern`,
  `SATELLITE_SCREEN_DEV_APPS` and the `screen_viewer` CLI reference viewer), and
  `IOPMAssertion` display keep-awake.
- **Linux host screen, sound, Steam Big Picture, keep-awake, and tray-less sign:**
  all media/GPU/display/D-Bus libraries are loaded at runtime via `dlopen` (zero new
  link-time dependencies; headless builds remain unaffected). Captures via Wayland
  `xdg-desktop-portal` ScreenCast + PipeWire (with persisted `screenRestoreToken`
  redacted from diagnostics, and explicit operator `POST /api/screen/choose-screen`
  consent) or X11 MIT-SHM/XDamage/XFixes/XRandR; encodes via NVENC, VA-API (zero-copy
  DMA-BUF VPP, Fedora stock-Mesa detection), Vulkan Video probing, and OpenH264
  software fallback with zero-reordering SPS headers; captures system audio via PipeWire
  or PulseAudio; launches/watches Steam Big Picture cleanly; inhibits sleep/screensaver
  via D-Bus; and shows a persistent resident notification with a Stop action plus
  `org.freedesktop.portal.Background` status on tray-less Linux desktops.
- **Cast devices:** Satellite looks for Cast devices on the PC's network while a Dish
  app asks for them, verifies device authenticity before starting anything on them
  ([`SECURITY.md`](SECURITY.md)), starts the Dish receiver, and streams H.264 video
  (capped at 1920×1080 @ 60 fps) and Opus audio over a built-in WebRTC media sender
  (ICE-lite, passive OpenSSL DTLS-SRTP, own SRTP/SRTCP, RTCP SR/RR/NACK/PLI/FIR/TWCC,
  1 Hz still-frame keepalive, and hang watchdogs) sharing the screen UDP port via
  RFC 7983 demux.
- The screen's state says whether this device or another sent the picture to a Cast
  device (`sentBy`). The operator's view says how the picture does there (`cast`,
  combining receiver `STREAM_METRICS` with sender RTCP/controller figures), how
  the last one ended (`castEnded`), and that this PC could not ask its network for Cast
  devices (`castBlocked`).
- The screen state notice: a heartbeat may carry the screen epoch the client last
  read, and `SCREEN_STATE` (`0x0018`) names the PC's. Both are counted in Debug.
- **Windows PC sound, apps, keep-awake and media socket:** event-driven WASAPI
  loopback capture (following default-device switches, skipping Satellite's own
  virtual pad endpoints, downmixing mono/5.1/7.1 and resampling to 48 kHz stereo
  in 5 ms blocks), Desktop / Steam Big Picture / Playnite detection, launch and
  gentle close, `PowerCreateRequest` keep-awake while showing the screen, and
  Windows UDP Segmentation Offload (`UDP_SEND_MSG_SIZE`) plus System32 qWAVE
  DSCP CS5 marking per viewer address.
- **Virtual display strategies, HDR10, virtual audio sinks, and per-stage telemetry (D-95):**
  - User-selectable host settings in **Settings > Screen and sound** (`screenDisplayStrategy`,
    `screenMatchClientMode`, `screenRefreshMultiplier`, `screenBlankPhysicalMonitors`,
    `screenHdrMode`, `screenPhysicalDisplayId`, `screenSoundStrategy`), synced across all
    six shipped locales (`en`, `bs`, `de`, `es`, `fr`, `pt-BR`).
  - Windows `SatelliteVDisplay` (`IddCx` 1.9/1.10 UMDF2 driver + native C++20
    `SatelliteVDisplayBroker` service + unnamed lock-free shared-memory IPC) and signed
    third-party virtual display fallback (`SudoVDA` / `MttVDD`), Linux compositor virtual
    outputs (KWin, Mutter, Hyprland, Sway, headless `gamescope`, direct
    `ext-image-copy-capture-v1` with DMA-BUF fence waits), and macOS runtime-probed
    `CGVirtualDisplay` with zero private framework linkage.
  - 10-bit PQ BT.2020 HEVC Main10 HDR10 pipelines across Windows (P010 HLSL + NVENC,
    AMF, oneVPL), Linux (VA-API, NVENC), and macOS (ScreenCaptureKit + VideoToolbox),
    plus NVENC/AMF/oneVPL Long-Term Reference repair and NVENC split-frame encoding.
  - Virtual sound strategies: Windows virtual render endpoint + `IAudioClient3` minimal
    period with verified loopback-continuity guard, Linux 5.0 ms PipeWire null sink, and
    macOS CoreAudio Process Tap `CATapMutedWhenTapped`.
  - Four-layer zero-lockout recovery stack for blanking physical monitors: driver/process
    watchdogs, atomic pre-change `display_topology_journal.json` crash recovery, global
    `Ctrl+Alt+Shift+R` hotkey + native tray and Dashboard **Restore physical displays**
    actions (`POST /api/screen/restore-displays`), and a 15-second confirmation rollback
    modal (`POST /api/screen/confirm-blank-monitors`).
  - Additive Protocol 6 `VIDEO` per-frame `capture10us`/`encode10us`/`VIDEO_FLAG_HDR10`
    fields, opt-in `0x07 CURSOR` codec, canonical 14-field `stream.telemetry` on
    `GET /api/screen` without bumping `screenEpoch`, and live per-stage latency telemetry
    on the Dashboard's Screen section.

### Changed

- Each port in the settings has a **Save** and an **Undo** of its own, and saving another
  screen port says beforehand whose picture or sound it stops.
- **The privacy policy** ([`PRIVACY.md`](PRIVACY.md)) says what becomes of the PC's screen
  and sound: both are off until you turn them on, go straight to a device you paired, and
  are never recorded. The Windows installer's Privacy page names all three things Satellite
  sends to the internet; it left out the check for a newer controller list.
- A device that pairs again through the operator's approval loses the session it had
  under its old key when it collects the new one, as it already did with the PIN.

### Fixed

- **Windows: the controller port is Satellite's alone.** A program that already held
  the UDP port (9876 by default) on one of the PC's addresses kept it beside Satellite
  and could receive the controllers' packets. Satellite now treats the port as taken,
  shows that it is not listening, and binds it once it is free.
- Windows: registry texts are read to where they end. An autostart entry with a stray byte
  behind it showed **Start with Windows** as off, a game folder that names an
  environment variable came back with leftovers of the text it was expanded from, and
  leftovers behind the folder of Intel's driver hid its video encoder.
- Windows before version 1903: Satellite did not find its own settings in a profile folder
  whose name has letters that the PC's code page lacks, so the settings and the paired
  devices were gone at every start. The same holds for its certificate, its id, GameStream's
  pairings and the newest controller list.
- Windows: in a folder whose path is longer than 260 letters, Satellite finds its helper,
  and its pairing link and the entries of its jump list start it.
- **Settings and paired devices survive a file that cannot be read.** When a virus scanner
  or a backup held the settings file for a moment as Satellite started, or the file was
  damaged, Satellite started with the default settings and wrote them over the file at the
  next change, and every device had to pair again. The same could happen to the
  certificate, after which every device warned of a changed identity, and to the PC's id.
  Now a file that cannot be read is left as it is and tried again until it can be, and
  nothing is saved over it meanwhile. Each of these files has a copy beside it that
  Satellite goes by until then, or starts from where the file is damaged, and the damaged
  file is kept under a name that says so. The dashboard, the tray and the log say what has
  happened.
- A certificate or key that is damaged, or two that do not belong together, is replaced
  from the copies, or by a new pair. Before, no device could connect until somebody
  deleted the files.
- **Start with Windows** and **Start at login** leave another Satellite's entry alone. The
  first change of any setting made an entry point to the Satellite that was running, a
  development build for example, and switching it off removed whichever there was. Now an
  entry is written when you change that setting, or when this Satellite's own has to follow
  a program that was moved.
- Linux: Satellite starts at login from a folder with a quote, a backslash, a `%` or a `$`
  in its path, in a desktop's session and in Gaming Mode.

### Clarified

- The heartbeat reports whether the virtual controller bus is open. With no active
  controllers a closed bus is normal. Clients use the capabilities response and
  controller setup results to identify an unavailable driver. The wire format is unchanged.

## 2.5.0

Protocol 5 lands with 16 dynamic private controller slots and session-scoped mouse control, paired with monochrome native trays and the Dish 1.0 persistent four-tab web App Shell.

### Added

- **Protocol 5 and session-scoped mouse control:** up to 16 dynamic private virtual controller slots, zero-pad `MSG_POINTER` session mouse input, an immediate-apply **Allow mouse control** host policy toggle (`allowMouseControl`), and Windows UIPI refusal notices (`MSG_POINTER_REFUSED`) so clients surface why pointer injection over an elevated window was blocked.
- **Dual-path pairing:** concurrent Path A rotating 4-digit PIN and Path B operator approval with live Dashboard tab badge, countdown, and Accept / Decline actions.
- **Nine-state OTA updater:** one shared update state machine across Dashboard, Settings, and native tray menus (`idle`, `checking`, `up-to-date`, `update-available`, `downloading`, `verifying`, `downloaded`, `installing`, `error`).
- **Monochrome native system trays:** native monochrome tray/menu bar icons across Windows (`Shell_NotifyIconW`), Linux (`dish-satellite-symbolic.svg`), and macOS (`NSStatusItem` template icon).
- **Dish 1.0 persistent 4-tab web App Shell (`Dashboard`, `Settings`, `Debug`, `Diagnostics`):** sticky header bar with live status pill, WAI-ARIA tablist navigation, trailing **Support Dish** link, Light/Dark/System Dish tokens (`dish-tokens.css`), responsive 2D layout with `44 px` coarse-pointer targets, asymmetric Dashboard with trailing Pairing rail and explicit backend and `Mouse` grant chips, confirmed **Forget** modal, 7-card immediate-apply Settings with scoped `UDP Port` Save/Undo and unsaved-change leave guard, pure telemetry Debug, and consolidated Diagnostics (`/diagnostics` with `/logs` compatibility alias) housing System Logs, **Report a problem**, and the canonical Network & Ports table.

### Changed

- Crash reporting (`crashReporting`) is now opt-in and off by default across Settings and the Windows installer, matching every Dish client.
- The README's table of apps says where Dish for iOS is, now that its first release exists: not on the App Store yet, with an unsigned IPA on GitHub. `SECURITY.md` names each product's supported minor (`2.5.x`, `1.5.x`, etc.) instead of one exact release.

## 2.4.0

Arch and Fedora users can install Satellite from its repositories again, and
every pin is at its latest release. No protocol change.

### Fixed

- The Arch package from Satellite's pacman repository shipped an AppImage
  that could not start: makepkg's strip step cut the squashfs image off the
  AppImage runtime, so `satellite-bin` 2.3.0 (946,553 bytes installed)
  carried the runtime alone instead of the 16,931,320-byte AppImage, and a needless
  `satellite-bin-debug` package was built beside it. The PKGBUILD now sets
  `options=('!strip' '!debug')`, publishing builds the package with
  `scripts/build-arch-package.sh`, and every pull request installs the
  package from a signed repository in an Arch container and fails unless the
  installed AppImage is byte for byte the packaged one and starts.
- The DNF repository refused to install 2.3.0: its `.repo` file checks
  package signatures (`gpgcheck=1`) and the repository's rpm was unsigned, so
  `dnf install satellite` stopped at "The package is not signed". The
  publishing script now signs every rpm it adds with the repository key, and
  every pull request builds the DNF and APT repositories with a throwaway key
  and installs Satellite from them with every signature check on. The
  release's own `satellite-x86_64.rpm` installs directly
  (`sudo dnf install ./satellite-x86_64.rpm`) on Fedora 42 and 44.
- On Windows, a junction or symbolic link inside the dashboard's folder could
  make Satellite serve a file outside it (cpp-httplib 0.67.0's fix, #2670).
- The Linux updater told an Arch install to upgrade with `yay -Syu
  satellite-bin`, an AUR helper command for a package the AUR does not carry;
  it now shows `sudo pacman -Syu satellite-bin`, which upgrades it from
  Satellite's pacman repository. The commands live in one header that a test
  holds to `docs/PACKAGING.md`.
- The MinGW build failed against OpenSSL 4, which returns a certificate's
  subject name as const; the self-signed certificate now gets a name of its
  own, which OpenSSL 3 accepts too.
- The key file's base64 encoder kept its accumulator in an int that
  overflowed after four bytes, which is undefined behaviour; it is unsigned
  now and writes the same text.
- The TLS certificate and key count as written only when closing the file
  succeeds too, so a write the disk never took is no longer taken for a
  certificate.
- Hashing a downloaded update fails when the read stopped on an error
  instead of hashing part of the file. On Linux a download whose file could
  not be written is an error rather than a finished download, and when a
  failed download cannot be removed the error says where it was left.
- The TLS private key, `server-key.pem`, was created with the umask's mode
  (usually 0644) and narrowed to 0600 only after the key was written, so
  any local account could read it in between; an existing key file kept its
  wider bits the same way. On Linux and macOS it is now owner-only from the
  moment it is created.
- On Linux, the battery and lightbar mirror under `/tmp/satellite` followed
  whatever it found there, so another local account could create that
  directory first, or a symlink inside it, and have Satellite overwrite a
  file of the user's. It now writes only into directories the user owns and
  nobody else can write, never through a symlink, and the
  `SATELLITE_SYSFS_PROXY_DIR` variable no longer moves it.
- On macOS, closing the virtual pad bus (which the adapter's destructor does)
  allocated memory, so an allocation failure there would have ended the
  process; it allocates nothing now. A pairing request whose device id is
  not UTF-8 is no longer handed to a notification that cannot carry it.
- On Linux and macOS, `config.json`, which holds every paired device's key,
  was written readable by every local account (0644 less the umask). It is
  written 0600 now, and when Satellite starts it narrows an existing
  `config.json`, its TLS private key and its keyfile to owner-only, saying so
  in the log. On a computer that other people also sign in to, the keys of
  devices paired before this update may have been read by those accounts;
  pairing those devices again replaces them.
- On Linux, Quit in the tray menu stopped the admin server but not the
  client API, so Satellite never finished exiting. Every way out (the tray,
  SIGINT, SIGTERM) now returns to `main`, which stops both servers, and a
  stop that arrives before a server has bound is no longer lost.
- On Linux, a relative `XDG_CONFIG_HOME` or `XDG_CACHE_HOME` is ignored, as
  the XDG Base Directory specification requires, and the directories
  Satellite creates under them and under `XDG_STATE_HOME` are created 0700.
  A directory that already exists keeps its mode.

### Changed

cpp-httplib goes from 0.58.0 to 0.67.0. Among nine releases of fixes, the
one that reaches Satellite directly is on Windows: a junction or symbolic
link inside the dashboard's mount point could serve a file outside it. The
Windows build ships the HIDMaestro 2.3.0 SDK, which embeds the same 2.1.0
driver (2.1.0.1716), so no machine reinstalls a driver and the version check
still verifies driver release 2.1.0; the seven profile copies are cut from
2.3.0's catalog files. sentry-native goes to 0.17.6 in both the vcpkg overlay
port and the Linux build; none of the 0.17.0 API changes touches a call
Satellite makes. The MSVC lane's libsodium, OpenSSL, opus and the ports
sentry-native pulls in are pinned by a `builtin-baseline` in `vcpkg.json`
instead of moving with the runner image. The Flatpak template builds
libsodium 1.0.22 and opus 1.6.1, the versions every other build ships.

The tools are pinned once, by SHA-256, in `scripts/tools.sh`: clang-format
23.1.5 (it finds nothing to change in the tree, so there is no reformat), sentry-cli 3.8.2 and linuxdeploy 1-alpha-20251107-1 (it was the
unpinned `continuous` build). Inno Setup is installed at 6.7.4 from its
checksum by `scripts/install-inno-setup.ps1` instead of whatever Chocolatey
served. The `.rpm` is built on Fedora 44 (Fedora 42 reached its end of life),
the Windows jobs run on `windows-2022`, and the macOS jobs name Xcode 16.4.

The CMake presets are now `release`, `debug` and `package`, with
`windows-mingw`, `windows-mingw-debug` and `windows-msvc` where the
toolchain differs, and the release builds every artifact through the same
preset and warnings-as-errors as pull requests. Work that ran only on a tag
now runs on every pull request through the same scripts, without signing or
publishing: the `.deb` and `.rpm` are built, installed and launched in their
containers, the Windows installer is compiled and taken through its silent
install round-trip, the `-DSATELLITE_UIACCESS=ON` build and its installer
are compiled, and the macOS bundle's `.dmg` is staged, mounted and run.
`scripts/package-in-container.sh` runs the Linux package lanes locally.
CodeQL now blocks and uploads its results. The version check also covers the
CHANGELOG heading, the AppStream release, the repeated pins and the facts the
documents name (the protocol number, the C++ standard), and the release
checks its tag against `VERSION`. `THIRD_PARTY.md` and `CODE_OF_CONDUCT.md`
are added, and the stale documents are corrected.

The security gates and the release hardening are the fleet's shared
`_security.yml` and `_release_harden.yml`, byte-identical in every
repository. OSV-Scanner moves to 2.7.1 and now scans the tree's manifests (the
helper's NuGet test packages) besides the vendored components, and a scan that
finds nothing fails; `.security/allowlist.yaml` is the only place a
vulnerability is accepted (`osv-scanner.toml` is gone). Releases are signed
with cosign 3.1.4: every file gets one Sigstore bundle,
`<file>.sigstore.json`, in place of the `.sig` and `.crt` pair 2.3.0 and
earlier carry; Grype 0.122.1 and Syft 1.57.2 run as pinned binaries. Every
pull request runs the hardening job as a dry run over the packages and the
installer it built. `SECURITY.md` gives the new recipe, the one for releases
up to 2.3.0, and the provenance check with `cosign verify-blob-attestation`.

Every artifact carries a components bill of materials written from its
build (`satellite-<lane>.components.spdx.json`, `scripts/write-sbom.py`):
the Windows installer names every vcpkg port it links, HIDMaestro, ViGEmBus
and usbip-win2; the AppImage every library it bundles, by its Ubuntu package;
every build the vendored cpp-httplib and nlohmann/json. The release's product
SBOM folds them in, where it used to name nothing but Satellite, and
`scripts/check-sbom.py` holds each to `THIRD_PARTY.md`.

clang-tidy 23.1.4 is pinned in `scripts/tools.sh` and runs the fleet's
shared `.clang-tidy` in every lane's build, test, lint and format job and in
`scripts/ci-local.sh` and `scripts/ci-local.ps1`, over the sources that lane
compiles; any finding fails it. Every finding it raised was fixed at its
cause, none suppressed. Bitwise arithmetic takes unsigned operands only,
through `src/core/bits.h` (the Dish clients' `Bits.h`); the converted
byte-level code, built from 2.3.0's sources and from this release's into
one harness, gives byte-identical output over 688,105 boundary and random
cases. Every test binary's main reports an uncaught exception as
a failed test, the macOS entry point prints what was thrown before such an
exception ends the process, and nothing built before `main` can throw. The
stdio results are read (`src/core/checked_io.h`), the Linux tray opens the
web UI without a shell, and the uinput node builders have no `goto`.

The `.deb` carries one lintian override, for
`appstream-metadata-missing-modalias-provide` on the uinput udev rule:
`/dev/uinput` is a virtual device, so there is no hardware modalias for the
metainfo to name. The deb lane fails if the override is anything more, and
on every other lintian warning or error. Test, bench and fuzz binaries stay
in their build directory instead of the source root.
`scripts/filter-sarif.py` is now one of the fleet's shared files, with its
own tests.

The HTTP servers, the pairing PIN's rotation, the updater and the controller
database are owned by each platform's `main` and handed to the routes and the
tray, instead of being reached through process-wide pointers and
function-local statics. The 16-bit message type is classified into an enum
with an explicit unknown before anything switches on it, and the session
keys cross `SessionService` as a 32-byte `std::array`. `scripts/ci-local.sh`
runs the shared security gates in an arm64 Linux container too, and stops
when a pinned tool cannot be installed.

## 2.3.0

Satellite reads the Dish fleet's controller database. It ships a copy of
dbVersion 1 (272 controllers, the data set every Dish app now carries) and,
ten seconds after start and then on the update check's schedule, asks
`https://dish.tinkernorth.com/controllers/v1/manifest.json` whether a newer
copy exists. A newer one is downloaded, every file checked against the
manifest's size and SHA-256, parsed, written beside Satellite's config and
made active; a check that fails at any step keeps the copy in use, and the
cache is swapped in by one rename, so a write that fails part-way leaves the
previous cache whole. Settings,
Updates gains *Check for controller updates automatically* (the new
`controllerDbUpdates`, on by default; off sends nothing) with *Check now* and
the last check's time and result. The request carries no query and no
identifier, and on Windows and Linux no user agent; `PRIVACY.md` says what the
host sees.

The catalog's `emulates.usb` lists now come from the active database: each
type lists the ids it stands for that a record of its physical twin family
carries, so served data can drop an id but never add one, and a test holds
the lists generated from the bundled copy to the ones the catalog always
served. A served record that needs a family or op this build lacks is kept by
name but changes no list, so an id it carries stays as Satellite compiled it.
The catalog's ETag now carries the database version
(`"<version>+<locale>+db<N>"`). Satellite mirrors the copy it uses at
`GET /api/controllers/v1/manifest.json`, `.../controllers.json` and
`.../strings/<locale>.json` on the client port, with `ETag` and
`If-None-Match`, for a Dish on a network without internet access; no client
reads it yet. Its manifest never lists a file it cannot serve: a published
file this build does not take (a locale it does not ship) is left out of it.

Each controller card on the dashboard has a *Test* button. It sends that
controller's Dish one RUMBLE (both motors at half for 500 ms), one LIGHTBAR
(white), one PLAYER_LEDS (the first LED), one TRIGGER_EFFECTS (a mild constant
resistance on both triggers), each only when the Dish said the controller
has it, and shows what was sent and what was skipped.
The light bar, LEDs and trigger effect show for 2 s; then the Dish gets
back the last value the game sent for each (a value the game writes during
those 2 s included), or off where the game never set one, so a test never
leaves the pad white. The test never touches the mic lamp, which on a Dish
also mutes the pad's microphone: a request naming `micLed` is refused (400),
and the game's own lamp writes reach the Dish as always, during a test too.
The route is `POST /api/connections/{id}/controllers/{idx}/test`; the messages
are the ones every Dish already handles, so no wire change. The card also
shows the last output the game wrote to the virtual controller and when
("Last from game: rumble, 3 s ago"), from the new `lastGameOutput` and
`caps` fields of `/api/connections`.

The Debug page gains *Save diagnostics*: one `dish-diagnostics.v1` file from
the new `GET /api/diagnostics`, with the virtual controllers, the connected
Dish apps as "Host 1", "Host 2", the debug counters, the backends, the
settings and the last 500 log lines, and with every pairing key, PIN,
address, device id and name and the network interface removed (log lines have
them replaced or masked: IPv4 and IPv6 addresses, pairing keys, and the id and
name of every device connected, paired, or met by the pairing and session
routes since start, each replaced in one pass so a short name never garbles
another word). Beside it, an email link to support@tinkernorth.com
fills in the subject and a summary; the file is attached by hand and nothing
is sent by Satellite.

The Debug page's form is now *Report a problem*: the person picks a category
(controller not recognised, no rumble or feedback, connection or latency,
audio, something else, a question), writes what happened and reads what the
file will hold before saving it. The file carries their words as
`report: { category, text, controller: null }`, the mail's subject is
`Dish support: <category> · Satellite <version> on <platform>` and its body
starts with their words. Log lines in the file now have this PC's name
replaced by "this PC".

Every virtual controller in that file, and in the new connection document
below, carries an `input` block (frames handed to the backend since the plug,
the rate over the last second, the second they last arrived) and an `output`
block (per lane, how many reports the game wrote, coalesced or not, and the
last value: rumble strong and weak, the light bar's colour, the trigger
effect blocks, the player LEDs mask, the mute lamp's state), so the PC side
and a Dish's own file describe the same pad the same way. The receive thread
counts the frames with one relaxed load and store per frame, its only
addition; the maintenance thread turns the count into a rate once a second.

A paired Dish can ask for `GET /api/connections/{connectionId}/diagnostics`
on the client port, with the same pairing proof the session routes take, and
gets the `satellite-connection-diagnostics.v1` document about its own
connection and nothing about any other: the Satellite version, platform,
protocol range and uptime, the backends, that connection's controllers
(requested and applied type, backend, whether HIDMaestro's composite with
controller audio is in place or fell back, caps, touchpad mode, motion, input
and output), the host's audio grants, the counters (process-wide, and marked
`"scope": "process"`), the controller database status and the last 200 log
lines about the connection (the lines naming its connection id or its device
id, which the session's lines now carry beside the name; never a line picked
by the name the client chose), with the asking client named "this connection",
every other one "another client" and the PC "this PC". 401 without a valid
proof, 404 for an unknown connection or someone else's. Not a wire change.

The AppImage now carries the dashboard and the bundled controller database
under `usr/share/satellite/web`, where Satellite looks beside its binary.
Every AppImage up to 2.2.0 shipped without them, so its dashboard had no
files; the build now fails unless the AppImage holds them at the sizes and
SHA-256 the manifest gives, Linux CI builds and runs the AppImage on every
pull request, and the release's .deb and .rpm are held to the same files.

On Windows, a DualSense, DualSense Edge or DualShock 4 whose composite
persona with controller audio could not be created, and that fell back to the
input-only persona, now says so in the log.

The contract now states what the audio caps promise. A client advertises
`mic`, `speaker` or `hapticAudio` only while it can and will carry that
direction right now: the pad's audio function reachable, the controller's own
switch on, this host's `controllerAudio` block granting the direction as the
client last read it, and no endpoint the client's platform refused to open.
The host streams, or lights the mute lamp, on the strength of a cap alone,
and for the haptics lane sends no rumble reduction beside the waveform, so a
cap the client would not honour is one it never sends, and one it can no
longer honour comes back off in a fresh descriptor. The clients read the block
when they open a session, so a direction switched on reaches a connected
client at its next session; one switched off stops at this wire at once. No
wire change: the clients already send the descriptor whole on every change.
The Debug page's row table is now held by a test to the fields `/api/debug`
writes, the haptic counters that tell the two renderings apart included.

## 2.2.0

Protocol 4, additive `[wire-coordinated]`: the accepted range is now [1, 4].
A Dish that speaks 4 appends a 32-bit word of extended buttons to every
INPUT frame, 17 bytes instead of 13, and can claim the new `extendedButtons`
cap. The word carries the buttons an Xbox pad has no room for, under SDL's
names: the four back paddles, the "…" button (misc1), the trackpad and
trigger clicks and the touch sensors (the contract's Extended buttons
section has the bits). Satellite reads INPUT by its length, so every shipped
Dish keeps sending 13 bytes and keeps working, and nothing Satellite sends
changes.

The Switch Pro's Capture button works. A Dish at protocol 4 sends its pad's
Capture, Share or "…" button as misc1, and a virtual Switch Pro presses
Capture, on HIDMaestro (Windows) and on uinput (Linux). The catalog gains an
`extendedButtons` type feature and `/api/server/capabilities` an
`extendedButtons` list per backend and type, naming the extended buttons each
type renders; every other type renders none yet.

New controller type 4, the DualSense Edge (`dualsenseedge`), on HIDMaestro
(Windows) and uinput (Linux): a DualSense whose four back buttons carry the
paddles a Dish at protocol 4 sends, rightPaddle1 and leftPaddle1 on the back
buttons and rightPaddle2 and leftPaddle2 on the Fn buttons. On Windows it is
HIDMaestro's dualsense-edge persona, with its composite for controller audio
and haptics like the DualSense, and the helper ships stream-free copies of
both Edge profiles beside the other Sony ones. On Linux it is a 054c:0df2
node with BTN_GRIPR, BTN_GRIPL, BTN_GRIPR2 and BTN_GRIPL2, the keys SDL3's
own device mapping reads as paddles when no gamecontrollerdb row claims the
pad (SDL ships none for the Edge on USB; SDL2 reads no paddles from these
keys). No Linux Edge has met hardware yet, so its paddles await that
verification. The catalog lists it last and it emulates only the Edge
itself, so no client picks it by default; ViGEm and macOS do not offer it. A
Dish at protocol 3 can already pick it and gets an Edge whose back buttons
stay up.

On Windows, Satellite now reads a HIDMaestro controller's version section
before it writes the controller, and again ten times a second. The section
is where HIDMaestro's SDK, its driver and its Xbox companion each say what
they speak. Satellite refuses the controller, removes it and logs why when
the section was not written by the SDK Satellite ships, belongs to another
controller (another program's at the same index), or shows a driver or
companion that failed its start or does not serve protocol 4. A controller
whose driver has not written its half yet is plugged but gets no input
until it has, for up to 15 seconds, the SDK's own start budget, stretched by
`HIDMAESTRO_TIMEOUT_SCALE` as the SDK stretches it. Satellite lists the
HIDMaestro driver releases it has verified, 2.1.0 so far; a driver from a
release it has not verified that still serves protocol 4 keeps working, and
the log says once that the release is unverified. A controller refused
after it was plugged gets no more input, passes nothing back (rumble, light
bar, audio), and shows as failed on the dashboard until its session lets it
go. `satellite-hm-helper.exe selftest` now checks each controller's section
against the installed driver.

On Windows, Satellite now notices when a HIDMaestro controller's device goes
away without Satellite asking: disabled, removed or crashed in Windows, or a
controller-audio pad whose USB/IP connection dropped. Until now such a pad
stayed plugged, took input that reached nothing, and was never replaced. The
helper looks at each controller's devices twice a second, and Satellite reads
what it found on every 100 ms tick.

A controller disabled in Windows (Device Manager) stays disabled. When every
part of it that takes input is disabled, Satellite writes it nothing, keeps
it, and shows it as disabled in Windows on the dashboard and in the log; once
Windows enables it again, Satellite writes it again with the latest input. An
Xbox controller is two things to Windows, a HID game controller and an
XInput device, and disabling one of them to drop a duplicate leaves the
other working: Satellite writes on, and the dashboard notes which one is
disabled ("XInput disabled in Windows"). A controller-audio pad's microphone
follows its audio function alone. Removing the pad in Dish and adding it
again plugs a new controller, as before.

A device that is gone or has failed gets time to come back: 15 seconds for a
UMDF2 controller, the time HIDMaestro gives a device to start (lengthened by
`HIDMAESTRO_TIMEOUT_SCALE`, never shortened), and 45 seconds for a
controller-audio one, which usbip-win2 imports again 30 seconds after a drop.
Input keeps going to it meanwhile, so a device that comes back carries on,
and the log says when it went and when it is back. That goes for each part
of a controller: an Xbox controller whose XInput device failed while its HID
game controller still works, or a controller-audio pad whose audio function
failed, counts as gone too, and only a part disabled in Windows is left as it
is. One that does not come
back is unplugged, and its Dish plugs a new controller a second or two later,
however often that happens: every Dish re-sends its whole session for it, so
its other pads stay plugged but pause for that round trip. If the helper
itself stops for 5 seconds, every controller it served is unplugged the same
way, a disabled one too, and comes back enabled. Unplugging a lost controller
never holds up the other controllers, even when Windows takes many seconds
to remove it, and a helper that died now and again no longer uses up
controller slots. Quitting Satellite waits for the helper to finish removing
its controllers: well under a second each, up to about 12 seconds for one a
program holds open. Starting Satellite again while the last one is still
closing now waits for it to finish and then starts, where before nothing
happened; starting it while it is still starting up opens its dashboard once it
is ready, and further clicks meanwhile do nothing more.

The watch needs a helper and a satellite.exe from this release, which agree
on it in their hello (protocol 2). An older helper keeps the old behaviour,
and the log says so once per connection; an older satellite.exe gets the
replies it always got. `satellite-hm-helper.exe selftest` now drives a real
session, disables and enables each part of a controller's devices, removes
them, and checks what the watch reports; `--composite` does the same for a
controller-audio pad, installing HIDMaestro's USB/IP transport for it. Close
any program that holds a controller open (Steam, with a PlayStation pad)
before running it.

The selftest also shows whether a held pad's input resumes: for the Sony
personas it writes a frame into the controller's input section before
anything is disabled and after each presentation is enabled again, and reads
the controller's HID collection until an input report carries it.
`hardware-selftest.bat`, from an elevated prompt, runs the selftest, its
`--composite` form and the devnode probe through
`scripts/hardware-selftest.ps1` and keeps their logs; it refuses to start
while Steam or DS4Windows runs unless given `-IgnoreHolders`.

A game's DualSense rumble now reaches the real controller without also
turning its light bar off. Newer DualSense firmware rumble packets (the
kind SDL games send) carry a mode flag in the same byte this decoder
mistook for "set the light bar", so every such rumble packet became a black
light bar that Satellite forwarded to the pad. The light bar is now set
only when the game asks for it, and those rumble packets are decoded as
rumble.
The dashboard no longer says "Touchpad: no surface" for a virtual DualSense,
which has a touchpad, and the touchpad hints now name both the DualSense and
the DualShock 4.
Battery wording in the dashboard and contract now says what the clients
send: the lower of the device's battery and the controller's battery.
Satellite now builds on Linux distributions that ship the newer
libayatana-appindicator (Debian 13 and later). That release marks the
function the tray used to create its icon as deprecated, and Satellite's
builds treat warnings as errors, so the tray failed to compile there. The
tray now creates its icon through the library's own properties, which every
release supports, and a test pins what the icon is created with.
The receiver test suite now compiles under GCC 14 (Debian 13 and later),
which rejected one line of it as an out-of-bounds write with warnings
treated as errors. The line was safe: the buffer it wrote to is a full audio
frame, and the suite passes under AddressSanitizer with bounds-checked
standard containers. GCC lost track of the buffer's size across a copy, so
the test now builds that buffer from the frame size directly.

The Windows helper now cuts all seven HIDMaestro profile copies it ships
from HIDMaestro's own catalog files at the pinned release, as it already did
for the Switch Pro. The DualSense, DualSense Edge and DualShock 4 copies used
to be written back out of the SDK. HIDMaestro's author confirmed that its
writer cannot carry a profile's protocol, state block, input reports or live
feature reports, and that the release's catalog files are the text the SDK
runs; the writer also writes out every setting a file leaves blank. Today's
Sony profiles have none of those parts, so their copies load as before and
nothing changes for a player, but a later release whose Sony profiles gained
one would have lost it silently. The six new files are hash-pinned beside
the Switch Pro's in `redist/SHA256SUMS`, and the helper's tests hold each
copy to its pinned file: only its name, its notes and its one edit may
differ. Every build of the helper also checks each pinned file against the
profile HIDMaestro.Core.dll carries inside it, as parsed JSON, and stops if
one differs or is gone, so a release whose files and SDK disagree cannot
ship a copy. The Switch Pro copy still sends its simple report on the clock,
which a real Pro Controller does not do, because Steam drops a Bluetooth
Switch pad that stays silent for three seconds; `redist/README.md` records
why and when to revisit it.

## 2.1.11

No protocol changes.
The Windows installer moves from HIDMaestro 1.9.2 to 2.1.0, so Satellite
runs beside other HIDMaestro programs instead of removing their controllers
and replacing their driver.

HIDMaestro 2.0 lets several programs share its driver: each touches only
its own controllers, a deploy upgrades an older driver in place or installs
beside it while another program's controllers still use it, and nothing
downgrades a newer one. The helper Satellite shipped was built on 1.9.2 and
predates those rules: its first plug removed every HIDMaestro controller on
the machine, its install replaced a newer driver with its own, and on a 2.x
driver its DualSense and DualShock 4 answered no calibration or firmware
read while its Switch Pro sent nothing. The helper now carries SDK 2.1.0
(driver 2.1.0.1716). It names a controller's shared sections by the
transport index the SDK assigns, keeps one identity per dish slot and
controller type, relays the Switch Pro's state block to the SDK, whose
protocol host now answers the Switch handshake and streams report 0x30,
and ships copies of the four Sony profiles it writes natively with the
SDK's new 4 ms idle repeat left out, so nothing but Satellite writes those
sections. Its Switch Pro copy sends the simple report on the device clock
instead of only on change: Steam keeps a Bluetooth Switch pad in simple
mode and drops it after three seconds without a report, so an idle Switch
Pro disappeared from Steam. The Sony motion scale follows HIDMaestro's calibration table,
16 counts per degree per second and 8192 per g, where the old driver's stub
implied 20 and 10000. The uninstaller runs HIDMaestro's own removal, which
refuses while another HIDMaestro program is running and says so, and
HIDMaestro's third-party notices are installed beside its license.
`satellite-hm-helper.exe selftest`, run as administrator, checks the idle
repeat, the profile copies, the Switch Pro state block and the section
names against the installed driver.

The Satellite Controller Broker service now gets the security descriptor the
installer always meant to set. A malformed string had made every install
skip that step, so the service ran with Windows' default descriptor and
interactive users could not start it themselves.

## 2.1.10

No protocol changes.
Saving settings, writing the log and keeping the dashboard open no longer
delay a controller's input, and Linux and macOS now keep log files.

In 2.1.8 a gamepad report took no lock, but the other messages a dish sends
still did, and so did some of the work Satellite does beside them. A
microphone packet read the audio settings behind the lock that a save of
the config file held while it wrote the file, every log line took a lock
that the log view shared, and each open dashboard tab built its own copy of
the dashboard behind the service lock every second. The worst of these, a
config save while the microphone streamed 1,000 packets a second, made the
first dish's slowest frame take between 0.5 and 1.7 ms in the loopback
benchmark. The receive thread now takes no lock for any message. Microphone
audio is decoded, and touchpad movement turned into mouse input, on threads
of their own; the settings are an immutable snapshot that a saver thread
writes out; the log is written by one thread through a queue; and the
dashboard is built once a second whatever the number of tabs. With the same
save and the same microphone the first dish's slowest frame is now under
0.2 ms, and in no scenario of the benchmark does the receive thread wait on
a lock.

Linux and macOS now keep a log file, as Windows does. Satellite writes
`satellite-YYYYMMDD.log` in `~/.local/state/satellite/logs` on Linux
(`$XDG_STATE_HOME/satellite/logs` when that is set to an absolute path) and
in `~/Library/Logs/Satellite` on macOS, starts a new file at each local
midnight, sets a file aside as `satellite-YYYYMMDD.1.log` when it passes
5 MB, and deletes files more than 7 days old. Until now those two platforms
kept only the last 500 lines in memory, for the dashboard.

`SATELLITE_CONFIG_DIR`, when it names a directory, makes Satellite keep
`config.json`, its TLS certificate and its machine id there instead of in
the per-user folder, on every platform. The tests and the benchmark set it
so that they never touch the settings of the Satellite you run.

A dish that reconnects from the same address under the same name no longer
rewrites the config file. A change that is made is saved within about
200 ms of the last one, so a run of toggles on the settings page costs one
write, and a save that fails is retried after a pause that doubles from a
quarter of a second to 30 seconds and is logged once.

Satellite connects to the HIDMaestro broker service when it starts, and
again after the dashboard installs the driver, so the first DualSense or
Switch Pro pad no longer pays for the connection when it is plugged; an
elevated helper is still started by the plug that needs one. Each request
to the helper now has its own time limit and one deadline for the request
and its whole reply: 10 seconds to say hello, to unplug a pad and to shut
down, and for the broker connection; 120 seconds to plug a pad, because a
composite pad's first plug can install the USB audio transport inside the
request; and 120 seconds for a helper started with a prompt to launch and
connect. A helper that misses a limit is dropped and the next plug starts a
fresh one, and a helper that has not exited 5 seconds after its shutdown
request is killed.

The dashboard keeps at most 8 event streams open. A ninth tab's request is
answered with 503 and `too many event streams`, and the dashboard retries
it after 2 seconds.

On Linux the virtual mouse that the touchpad drives is created when the
touchpad first moves the pointer, and now stays registered until Satellite
exits. It used to be removed when the last virtual pad went away and
created again at the next touch.

Each release now carries a measurements report. After the build, the
release workflow runs the lock path benchmark on a Windows runner and
attaches `measurements-<version>.md` and `measurements-<version>.json` to
the release: the first dish's latency in eight scenarios on both backends,
how long each lock was waited on by each thread, and a headline for anyone
who plays: the latency Satellite adds to each input, also as a share of a
frame, the input rate it sustained, the longest pause another player's
connection caused, and the number of locks on the input path, which is
zero. A release whose
benchmark shows a dish stalled for half of a 500 ms plug, 250 ms, while
another dish plugs a pad, or the receive, pointer or microphone thread
taking any lock, stays a draft, and a 99.9th percentile or a maximum that is
more than twice the previous release's, and more than 100 us above it, is
flagged as a warning.

On Windows, Satellite now creates its whole folder under the local app data
directory when it is missing. It used to create only the last two levels, so
a Windows account other than the one that ran the installer, or a portable
copy, got no log file and no crash dump.

## 2.1.9

No protocol changes. One licensing fix in the Windows installer.

The installer now installs HIDMaestro's own license beside
`satellite-hm-helper.exe` as `LICENSE-HIDMaestro.txt`. The helper is
published self-contained, so `HIDMaestro.Core.dll` ships inside it and the
MIT notice belongs with it. The text is staged out of the same hash-pinned
release zip as the SDK assemblies, so a pin bump carries the matching one
along by itself.

## 2.1.8

No protocol changes. The client API gains one refusal, described last.

A dish connecting, adding a pad or going away no longer freezes every other
dish's controllers. Plugging a virtual pad waits for Windows Plug and Play,
or for the HIDMaestro helper, and Satellite held the lock that every
controller's input passes through for that whole wait, so every other pad
stopped for a fifth of a second or more and then caught up with a burst of
stale input. The same happened when a session closed or timed out, and a
heartbeat or a motion sample arriving during the wait stalled the input
behind it as well. Input now passes through the service without taking a
lock, and plugging and unplugging run outside every lock the input path can
reach, in the service and in the ViGEmBus, HIDMaestro, uinput and macOS
backends. A dish's own pads keep working while it adds
another. In the loopback benchmark, with one dish streaming at 8,000 Hz
while a second dish's connect plugs a pad, 1,830 of the first dish's frames
arrived more than 1 ms late and the longest gap was 202 ms; now none is
late and the slowest frame takes under 0.1 ms.

When a session's first datagram arrives, its pads' light bar, trigger
effects and player LEDs are sent again on the next 100 ms maintenance tick
rather than at once. On Linux each controller report now reaches uinput in
one write instead of about twenty.

A `PUT /api/connections` for a new device while 32 sessions are open is now
refused with 503 and `tooManySessions`. Each session holds one of 32 slots
the input path reads without locking, twice the 16 virtual pads a host can
carry, so no real setup reaches the limit.

## 2.1.7

No protocol changes. Two things the log left unsaid are now in it.

Windows shutting down or restarting with Satellite open never left a line
in the log. The shutdown handler wrote its "Shutting down: session ending"
line into the in-memory ring, and Windows ended the process before the
writer thread's next once-a-second drain reached the file, so a log that
stopped mid-session looked the same whether Satellite had crashed or the PC
had been restarted. The handler now waits for the line to reach the disk
before it returns. A log that ends without a "Shutting down" line now means
the process, or the PC, died.

A dish that keeps sending to a session Satellite no longer has, because
Satellite was restarted or the session was reaped, was visible only as a
counter on the diagnostics page. The receiver now logs once when such a
stretch of datagrams begins, with the sender's address, and once when it
ends, with how many were dropped. The dish opens a new session on its own
once its heartbeats go unanswered, so the line explains a short gap rather
than asking for action.

## 2.1.6

No protocol changes. The dish's touchpad mouse going dead after a game
exits is now visible in the log and on the diagnostics page, and a signed
build carries the fix.

When a game closes, Windows can hand the focus to a window of a more
privileged process, and from then on it drops the mouse input Satellite
injects for the touchpad while everything in Satellite looks healthy: the
session is up, the packets arrive, the virtual pad keeps taking reports.
The pad seemed dead for the same reason: Steam Input had switched it to its
desktop mouse-and-keyboard mapping, which Windows withheld in the same way.
Satellite now counts the pointer frames Windows accepts and refuses, logs
once per stretch of refused frames which window had the focus and once more
when input gets through again, and shows both counts on the diagnostics
page. A link that goes quiet is logged before the reaper removes it, with
how long it has been silent.

The fix is Windows' UIAccess accessibility privilege, which lets an
application's injected input reach such a window. Windows grants it only to
a signed executable installed under Program Files, so a signed Satellite
build requests it in its manifest, logs at startup whether it holds it, and
reports it on the diagnostics page; its installer accepts only a Program
Files destination and moves an install found elsewhere there. Releases are
not signed yet, and an unsigned build requests nothing and behaves as
before.

The installer now shows what can leave the PC before anything is installed
and lets you turn off the update check and crash reports right there; a
silent install takes `/UPDATECHECK=no` and `/CRASHREPORTS=no`. Satellite
applies the choice on its first start, and Settings keeps working as before.

The installer asked about autostart and the desktop icon on every upgrade,
because its check for a previous install never matched; it now asks on the
first install only and keeps the earlier choices on an upgrade.

## 2.1.5

No protocol changes. Crashes that Windows ends on the spot now reach the
crash reports.

Some crashes never reach a handler inside Satellite: a return address the
processor's shadow stack rejects, a failed stack-cookie or control-flow
check, heap corruption. Windows ends the process at once, and only Windows
Error Reporting sees the crash, as with 2.1.3's crash on the receive thread.
Satellite ships `crashpad_wer.dll` so that Windows Error Reporting can hand
such a crash to the crash reporter, but the build left out the code that
registers it with Windows, so it was never loaded and none of these crashes
was reported. With *Share crash reports* on, Satellite now registers it at
startup (Windows 10 version 2004 or later) and these crashes are reported
like any other. Windows then leaves the minidump to the crash reporter,
which keeps it under `%LOCALAPPDATA%\TinkerNorth\Satellite\sentry\` rather
than in `dumps\`; the privacy policy now says so. A build that ships the
module without registering it now fails.

## 2.1.4

No protocol changes. Controller input that reached the receiver just as its
wait timed out could be lost.

On Windows the UDP receiver waited for each datagram with a 10 ms timeout,
only so it could notice when Satellite was closing. When a datagram arrived
just as that timeout expired, Windows could take it off the socket and still
report a timeout, so the receiver never saw it: a dropped button press or
stick update. 2.1.3 also crashed once on the receive thread in a way that
points at the same timed-out receive. The receiver now waits without a
timeout, and Satellite wakes it explicitly when it closes, so each datagram
takes the same path as before and the receiver no longer wakes a hundred
times a second while idle. The mDNS responder, which does need its timeout,
now keeps its receive pending across it instead of abandoning it.

## 2.1.3

No protocol changes. The in-app update flow, from Download to the new
version.

Clicking **Download** on a page opened from the tray or the update toast
showed nothing until a refresh: only the dashboard subscribed to the live
stream, so Settings fetched the update state once and never again, and a
check started there sat on "Checking for updates…" for good. Settings now
follows the stream too, every update button answers with the state it left
the updater in, and the banner keeps its buttons across the once-a-second
refresh, so a click is never lost and keyboard focus stays put.

The banner walks the whole flow on the dashboard and in Settings: the check,
the download with its progress (an open-ended bar when the size is unknown,
and a note when no data arrives), verification, ready to install, the
restart, and once the new version answers, "Satellite updated to X", or that
the update did not finish. During the restart the page says Satellite is
restarting instead of "Server Unreachable", and it reloads itself so the new
version's page is the one on screen, also when the install was started from
the tray. The web UI's files are now served with `Cache-Control: no-cache`,
so that reload cannot pair the new page with cached scripts from the old
version. A tab in the background pauses its live stream and catches up when
it is shown again.

Cancelling a download goes back to the available update instead of an
error. **Try Again** retries the step that failed: the check, the download,
or the installer launch, which no longer downloads the installer again.
**Install Later** now hides the dashboard banner until the next check, as
**Remind Me Later** does; Settings keeps showing both. Declining the Windows
administrator prompt says so instead of `ShellExecuteEx failed (GLE=1223)`.
The driver banner's **Download and install** shows that it is working while
Satellite looks the release up, and says so if that fails.

Satellite now remembers the installer it downloaded and verified. A check,
manual or the daily one, used to throw it away and offer the same version for
download again; now a check that finds that release keeps it ready to
install, and so does one after the installer failed to launch. A daily check
that fails while an update is already known keeps showing that update
instead of hiding it behind an error.

Every `POST /api/updates/*` action now replies with the update snapshot, and
a request the updater accepted already shows its new state there. The
snapshot carries `dismissed`, and `POST /api/updates/retry` is new.

## 2.1.2

No protocol changes. Feedback on a ViGEm pad, a relaunched client's pad
state, a crash a paired client could cause, the vendored components, the
HIDMaestro SDK a locally built installer ships, and the dashboard's dish
glyph.

The dashboard's dish glyphs aimed up and to the left while their signal
arcs sat at the upper right. The reflector now faces the signal in every
state, and the Dish icon the dashboard shows for a paired phone follows.

Two of the three ViGEm personas never carried a game's feedback right. The
DS4 persona asked the driver for its notifications with a read-write request
code where the driver dispatches a write-only one, so the very first wait
failed and the worker returned: no rumble and no light bar ever came back
from a ViGEm DS4 pad. The Xbox 360 persona read the driver's notification
with the player-LED slot first, so a game's small motor arrived as the strong
one and the LED slot as the weak one, and the DS4 layout had its two motors
the other way round as well. The codes and layouts now match the driver's own
source, and the tests drive each notification through the real adapter as
the driver's bytes.

A session's first authenticated datagram now brings each pad's light bar,
trigger effects and player LEDs again. The satellite coalesces those states
and re-sent one only when the game changed it, so a client that relaunched
(Android, once the system had killed the app in the background) or a state a
game set before the client's first datagram was routable stayed dark until
the game moved. The mic lamp is deliberately left out: on the desktop clients
it also mutes the pad's microphone amplifier, and a replay would undo the
user's own unmute. RUMBLE is a command with its own refresh and audio is a
stream, so neither is replayed. `docs/contract.md` says which states come
again and why.

A paired client could crash the satellite with a deeply nested JSON body:
nlohmann/json copies, compares and dumps recursively, and a 30 KB body nested
about 5000 deep overflowed the stack once `PUT /api/connections` copied its
`hostFeatures` out. Bodies nested past 32 levels are now refused before
anything copies them, by a linear pre-pass that runs before the document
exists; the deepest document the satellite reads is 5 levels (GitHub's
release list) and no client body is deeper than 4. A garbled or non-object
body on that route is also refused with 400, as the contract says, where it
used to read as the empty desired set: 200, and every pad unplugged.

Vendored components: cpp-httplib 0.56.0 to 0.58.0, which carries 0.57's
fixes for chunk-line request smuggling and unbounded trailers. The OSV gate
had scanned nothing since it was written (OSV-Scanner finds no package source
in vendored C++); it now scans each component by the upstream commit its pin
names, fails on a pin upstream does not have or a lockfile that yields no
packages, and CONTRIBUTING and SECURITY.md describe the gate that actually
runs, including its one blind spot (libsodium tags releases on a branch its
fixes do not descend from, so the hand review stays).

The bundled HIDMaestro SDK moves from 1.9.0 to 1.9.2 (driver INF 1.8.1.2248,
so a machine on the 1.9.0 driver sees the outdated banner until the
installer's helper reinstalls once). Its shared-memory contract and the four
profiles the satellite plugs are byte for byte what 1.9.0 shipped; what
moved is the USB transport under the composite personas: usbip-win2 0.9.8.1
is bundled, a machine HIDMaestro put on 0.9.7.5 or 0.9.7.7 moves to it by
itself in a Windows session where the host controller has not carried a
device yet, and the SDK now speaks the 0.9.7.x, 0.9.8.0 and 0.9.8.1 request
formats, so a usbip-win2 0.9.8.0 that another program installed (Handheld
Companion's, for one) no longer refuses the DualSense and DualShock 4
composite personas.

A locally built installer could ship an older HIDMaestro SDK than its pins
named. `scripts/fetch-redist.ps1` unpacked the SDK into `redist/hidmaestro/`
only while that directory was empty, so a checkout that staged 1.7.0 in
August kept it through the 1.9.0 and 1.9.2 bumps: the helper deployed driver
1.4.7.12 while satellite.exe, pinned to 1.8.1.2248, reported `update
available, this Satellite ships 1.8.1.2248` on the machine the installer had
just set up, and the banner's install button, which runs that same helper,
could not change it. The staging is now stamped with the zip it came from and
re-staged when the pin moves; after staging, the script reads the
`hidmaestro.inf` `DriverVer` out of the SDK assembly and fails when
`driver_pins.h` disagrees; `satellite-hm-helper.exe sdk-version` prints the
SDK and driver a built helper carries, and `scripts/verify-helper-sdk.ps1`
holds the published helper to the same pins after every publish, locally and
in CI. That last gate caught a second way to ship the old SDK: an incremental
`dotnet publish` over a re-staged SDK copies the new assembly beside the
helper but keeps the previous compile and single-file bundle, because the
staged file's own timestamp is older than them; the local scripts now publish
from a clean `bin/` and `obj/`. The setup log records each driver's detected
version, the decision taken and the exit codes, which the log of the install
that surfaced this did not. Releases built in CI were not affected: a fresh
runner stages from the pinned zip and publishes from nothing.

Smaller: one hex encoder in core spells every key, salt, digest, id and MAC
address the satellite writes as text (six hand-rolled copies retired, session
tokens and connection ids included, byte for byte what they wrote before);
the speaker stream's Opus mode and in-band FEC are pinned by tests (it
encodes as Hybrid because in-band FEC and the loss hint are set together, and
turning either off would hand it to CELT and delete that FEC); and the
comments that described those two things wrongly are corrected.

## 2.1.1

No protocol changes. Windows crash visibility, and an updater fix.

Four times in one evening the app died with a pad plugged in and nothing
recorded it: no minidump, no Crashpad report, no Sentry event, no Event
Viewer entry. The process switched Windows Error Reporting off for itself
at startup, and the crashes a hardened build produces (a stack-protection
or control-flow check firing, or an `abort()`) never reach the handler that
writes the local dump and hands it to Crashpad. Windows Error Reporting now
stays on with only its dialog suppressed, so every crash leaves an
*Application Error* event; Crashpad's Windows Error Reporting module,
`crashpad_wer.dll`, is built, shipped and registered, so those crashes reach
Sentry under the same *Share crash reports* switch; the installer adds a
per-app dump policy so they also leave a minidump in the usual `dumps\`
folder; `abort()` is hooked and chained into Crashpad with a minidump of its
own; the local minidump is written off the crashing thread, so a stack
overflow still gets one; and the log keeps its last lines through a crash
and says why the process is leaving on a normal exit, at logoff, or when the
installer closes it. `satellite.exe /crash-test`, `/crash-test=abort` and
`/crash-test=fastfail` prove each path on any machine.

The updater could end the process on its own. Queueing a download and then
skipping that version in the moment before the worker picked it up made the
worker lock a mutex it already held, which the Windows runtime turns into an
exception nothing catches. It now broadcasts after releasing the lock.

## 2.1.0

Protocol 3, additive: the accepted range is now [1, 3], so every shipped Dish
keeps working at its own version and a Dish that speaks 3 gains the DualSense
HD-haptics lanes. Also the Windows driver SDK bump and vendored-library
updates below.

The bundled HIDMaestro SDK moves from 1.7.0 to 1.9.0 (driver INF 1.4.7.12 to
1.8.1.958; the installer's helper reinstalls it, no reboot). Three things
change for a user. A virtual Xbox 360 pad no longer tells XInput it runs on an
empty battery: 1.7.0's reply to `IOCTL_XUSB_GET_BATTERY_INFO` put WIRED/FULL
one word early, so every game that surfaces battery state warned the moment
the pad appeared (SDL read it as 10 %). A virtual controller now keeps the
same device paths, container id and USB serial across recreation, restarts,
reboots and driver upgrades, so a program that keys a binding on the device
path keeps it; the paths change once, on the first run after this upgrade.
And the composite personas' USB transport is usbip-win2 0.9.7.5 (0.9.7.7
before): a machine an earlier Satellite put on 0.9.7.7 is moved in place the
first time the transport is idle, with nothing to do. The shared-memory
contract Satellite reads is byte-for-byte the same, and Satellite still passes
no identity key, so the 1.8.x boot-loop bug (an `index:N` key handed back to
the SDK) never applied here.

Protocol 3. A DualSense game that vibrates through Sony's own pad library
authors the effect as audio on the pad's HD-haptics lanes and never writes a
motor byte, so a streamed pad stayed still in it while a local one shook.
The helper now hands those lanes (channels 3/4 of the composite's output
stream) to Satellite on a ring of their own, and Satellite sends them down as
HAPTIC_AUDIO 0x0015 to a client that advertises the new `hapticAudio` cap, or
reduces each 20 ms window to motor strength on the existing RUMBLE path for a
client that only advertises `rumble`, mixed with the game's HID rumble by MAX.
A `controllerAudioHaptics` switch beside the mic and speaker ones stops both
renderings at once; `/api/server/capabilities` gains
`controllerAudio.hapticAudio`, the catalog gains the `hapticAudio` slug on the
DualSense type, and `/api/debug` gains the lane's counters. No frame shape
changed and the accepted range is still [1, 3], so every shipped Dish keeps
working at its own version and gains the rumble reduction without an update.

The satellite now owns a rumble's lifetime. A RUMBLE packet runs a client's
motors for its duration and then stops, but the satellite forwarded a game's
level once and coalesced every identical repeat, so a level a game held for
longer than half a second died on any client whose actuator runs per command
(SDL pads, the phone vibrator) while a Direct-claimed pad, whose raw path
ignores durations, ran on. A maintenance tick re-sends a held level every
200 ms, sends the stop itself when a haptic reduction's stream ends without a
silent window, and the coalesce cache is no longer trusted past the client's
duration. Clients need no change: honouring the duration was always enough.

An idle Sony pad on the HIDMaestro backend keeps reporting. Every Dish client
sends INPUT on change only, while a real DualSense reports every 4 ms whether
or not anything moved, and Sony's own pad library depends on that: it opens a
pad by waiting for its next input report, so a game built on it (007 First
Light among them) sat at controller setup until the player touched the pad,
and could read a pad whose reports stopped as gone. The same maintenance tick
now re-publishes an idle DualSense or DualShock 4 persona's last frame every
100 ms with its free-running clocks advanced, exactly as the pad itself
would. Clients need no change and must not send keepalive input.

## 2.0.4

No protocol changes. Windows driver and installer fixes.

The app window is now a hidden top-level window instead of a message-only
one. Message-only windows are excluded from broadcast messages, so
WM_QUERYENDSESSION never arrived: Windows logoff and shutdown never reached
the app, and the installer's Restart Manager could not close it, leaving
"Setup was unable to automatically close all applications" and a file it could
not replace. The installer also force-closes an app that never answers, and
the toast Accept/Reject buttons now reach the running instance.

An in-app update brings Satellite back up afterwards. Nothing did: the app
closes itself, so Restart Manager has nothing to restart, and the finish-page
launch entry is skipped by a silent install.

Drivers can be fixed without hunting down an installer. The HIDMaestro driver
installs straight from the dashboard using the helper Satellite already
ships, and the driver banner now downloads and runs the verified installer
itself instead of opening a release page in whichever browser is viewing the
dashboard. The ViGEmBus guidance points at the installer that carries it
rather than at upstream, and an unresponsive bus asks for the restart that
actually clears it.

## 2.0.3

No protocol changes and no changes to the shipped application. The release
workflow asserted the .rpm contents through a pipe into `grep -q`, which under
`pipefail` reports 141 when grep exits on an early match before rpm finishes
writing; 2.0.2 failed that way on a package that was correct. The assertions
now match against captured output.

## 2.0.2

No protocol changes. Fix release for the Windows driver banner, which lied
twice on a fresh install: its "Get installer" button linked
`releases/tag/v<version>` although tags have been bare since 1.0.0, and
ViGEmBus reported an update as available because the pin it compared against
was the setup bundle's version (1.22.0) rather than the driver that bundle
installs (`ViGEmBus.sys` 1.21.442.0). The installer made the same comparison
and so re-ran the bundled ViGEmBus setup on every install; that run always
exited "same-or-newer already installed", so nothing was ever downgraded.

## 2.0.1

No protocol changes. Fix release: the AppImage self-update no longer replaces
the binary underneath a running satellite. The helper script waited 30 seconds
for the old process to exit and then swapped whether or not it had, leaving a
live process to page-fault on an AppImage that had moved out from under it. It
now aborts and leaves the install untouched; the next update check offers the
release again.

## 2.0.0

Everything below ships as 2.0.0. The version number is aligned across the
Dish and Satellite family for this release: protocol 2 spans all of it
(controller feedback, controller audio, negotiated versioning), and a mixed
fleet is exactly what the negotiation in `docs/contract.md` exists to keep
working. The HIDMaestro backend, the composite audio personas and the
unified build story (one script contract shared by CI and local builds)
land here too.

The diagnostics page tells both halves of the story. `GET /api/debug` was
eight counters about inbound UDP plus one backend name, and the page built on
it showed one direction, named only the preferred backend (so a Windows box
with both drivers only ever said "ViGEm"), and painted an idle-but-healthy host
red because it read `backendAvailable` -- which means "the bus is open right
now", not "the driver works". The payload gains three blocks. `rx` counts
accepted inbound messages by type (input, heartbeat, motion, battery, pointer,
mic audio) and the four ways a datagram is refused before any decoder sees it
(`malformed` for a known opcode that failed its length guard, `unknownType`,
`runt`, `unknownToken`). `tx` is the direction that had no telemetry at all:
datagrams and bytes sent, split across heartbeat acks, rumble, lightbar,
trigger effects, player LEDs, speaker audio, the mic lamp and session closes,
plus `unroutable` / `encryptFailed` / `oversize` / `sendFailed` -- the last of
which required checking `sendto`'s return value, which the client adapter had
been discarding. `audio` reports the health of the streams this release turns
on: mic frames accepted, arrived-too-late and dropped (a partition of every
inbound frame), how many reached the pad by decode, by Opus in-band FEC and by
concealment, and on the way out how many speaker frames were sent, suppressed
as digital silence, failed to encode, or lost to lock contention. Alongside
them: client-API 401s split `notPaired` / `badProof`, reaped sessions, and the
host gauges the page previously had to infer (`webPort` -- which the old page
read but the server never sent -- `mdnsResponderActive`, `clientApiListening`,
live connection and controller counts).

None of it touches the gamepad hot path, and the split is deliberate rather
than incidental: the inbound counters live only in the receiver's rejection
branches and its cold non-gamepad dispatch branch (`DispatchResult` grew a
`handled` flag so the receiver can tell a malformed frame from an unrecognised
one without re-parsing, keeping `inner_dispatch.cpp` free of globals as its
portable test build requires), the outbound ones sit in
`ClientAdapter::sendEncryptedPacket`, which no gamepad packet reaches, and the
audio ones in `SessionService` under locks those paths already hold. Inbound
byte counting is deliberately absent: it would cost an atomic add per packet on
the accepted path. `maxLoopUs` keeps its read-and-zero window semantics for
benchmark tooling, and a new `peakLoopUs` reports the peak that field could not:
the receiver's thread-local high-water mark never resets, so a zeroed
`maxLoopUs` climbs again only on a new all-time record, which is why the page's
"peak" read 0 nearly always. The page itself is rebuilt around a bidirectional
flow diagram, six grouped sections, a mirrored in/out traffic chart and a list
of every backend the host reports with its vendor, mode, audio capability,
lifecycle and installed-versus-bundled driver version; it degrades to em dashes
against an older satellite rather than rendering `undefined`, and it stops
polling when you navigate away instead of fetching `/api/debug` twice a second
for the life of the tab.

No elevation prompt when a controller connects. Creating a HIDMaestro
virtual device needs an administrator token, and until now Satellite got
one by spawning `satellite-hm-helper.exe` with `runas` on the first
HIDMaestro plug of each session: one UAC prompt, at the exact moment
nobody is at the PC, because the pad is on the phone across the room. Setup
now registers the same helper as the LocalSystem service `SatelliteHmBroker`
("Satellite Controller Broker"), demand-start, and Satellite talks to it over
the well-known pipe `\\.\pipe\satellite-hm-broker` instead. Nothing about
the hot path changes; the broker only does what the spawned helper did
(create the SwDevice, duplicate the section and event handles into the
satellite process, tear down on disconnect). What changes is who holds the
token: the pipe's DACL admits interactive logons only, the broker admits a
connection only when the client is the installed `satellite.exe` beside it,
and Satellite accepts the pipe only when its server PID is the registered
service's PID, so a squatted pipe name is refused rather than trusted.
Setup grants interactive users SERVICE_START and installs a named-pipe
service trigger, so the service is started by whoever connects first and
exits after five idle minutes; a PC with no controller plugged runs no
broker. The `runas` path stays as the fallback when the service is absent
(`/HIDMAESTRO=skip` installs, hand-removed service, a second concurrent
session refused as `busy`), so the one remaining UAC prompt is the one an
administrator opted into. The helper gains `service` (SCM-hosted) and
`broker` (console, for debugging) modes; `hello` answers `"broker":true`
over the service so the log says which path a session took.

Driver status on the Windows dashboard, and an upgrade path that never reboots
behind your back. `GET /api/backend/status` and `GET /api/server/capabilities`
now fill each backend's `driverVersion` on Windows (the ViGEmBus.sys file
version; the HIDMaestro driver-store INF `DriverVer`) and gain three additive
fields beside it: `bundledVersion` (what this Satellite build's installer
ships for that driver, null where it ships nothing), `versionState`
(`current` / `outdated` / `newer` / `unknown`, derived server-side so no client
has to compare version strings) and `restartPending` (ViGEmBus only: the bus
device node reports `DN_NEED_RESTART`, which is what a driver upgrade that
returned 3010 leaves behind until Windows restarts). The dashboard renders a
driver banner off those fields on Windows hosts: a quiet green strip when both
drivers are installed and current, and an amber or red banner naming what is
missing, outdated, unresponsive or waiting on a restart, with the fix as the
action. If a Satellite update is already available or downloaded, the banner
routes to it, since the installer carries both drivers; otherwise it links the
installer for the running version. The upgrade path itself had one real hole:
the in-app updater ran the installer `/VERYSILENT` without `/NORESTART`, and a
bundled ViGEmBus upgrade over an older driver (1.21.x is common in the field)
can return 3010, which a very-silent Inno run answers by rebooting the PC
without asking. The updater now passes `/NORESTART`, the installer logs driver
failures instead of raising a modal when it runs under `/OTA` (there is nobody
at the keyboard to dismiss one), and the banner's restart-pending row is how
the user learns the reboot is owed. The pinned versions live in one header
(`src/platform/windows/driver_pins.h`) and `version-consistency.yml` fails the
build if `installer.iss` drifts from it; bumping the HIDMaestro SDK now also
means re-reading the INF version its `HIDMaestro.Core.dll` embeds (the recipe
is in `redist/README.md`).

Controller audio, split per direction and no longer paying for silence: one
`controllerAudio` switch turned both directions on together, so a host that
wanted the pad's microphone had to accept its speaker too, and the speaker
carries whatever Windows renders into the endpoint. `controllerAudioMic` and
`controllerAudioSpeaker` now join it and gate the WIRE rather than the persona:
HIDMaestro has no mic-only USB Audio function, so both Windows endpoints exist
either way and only the network traffic stops. That also lets those two reach
a stream already playing, which the master switch cannot: it decides whether a
kernel transport is installed at all, so it lands at the next plug.
`controllerAudioKeepDefaultDevice` is a fourth setting: Windows promotes a
newly arrived endpoint to the default playback device, which is the real reason
controller audio looked like it forwarded everything, and with it on Satellite
puts the previous default back. Absent keys read as on, so an upgraded config
keeps the behaviour its owner chose. All four ride `GET /api/status`, and
`GET /api/server/capabilities` gains a top-level `controllerAudio` block
(`enabled` / `mic` / `speaker`, each ANDed down to what will actually flow)
rather than `/api/catalog`, whose ETag is server version plus locale and must
stay static identity. The speaker path also stops sending digital silence: an
all-zero 20 ms window is neither encoded nor sent, and deliberately does not
advance `seq`, because a suppressed window is not a hole and concealing one
would have Opus invent noise where the game wrote none (~28 kbps of Opus,
~52 kbps on the wire once framing is counted). DTX goes on the mic encoder
only; the speaker declines it, since that gate cuts anything ~26-30 dB below
the recent peak and turns a reverb tail into comfort noise. Correcting the
record while here: the loss hint, not the application, picks the mode, so both
streams are Hybrid fullband and both really do carry in-band FEC (8.4 dB
recovery against -1.3 dB for blind PLC on the speaker stream); dropping the
hint to reach CELT would silently delete it.

Controller audio, the pad end: an emulated DualSense or DualShock 4 v2 now
presents Windows the microphone and speaker the physical pad does. HIDMaestro
materializes the identity's composite persona (`dualsense-composite`,
`dualshock-4-v2-composite`) instead of the plain one, and two new
shared-memory rings alongside the driver's input/output pair carry PCM between
the elevated helper and satellite: speaker up from the helper, microphone down
to it, each a 32-slot seqlock ring with a doorbell, the same shape the driver's
output ring already uses. The rings speak the wire's channel layout at the
persona's own sample rate, which splits the work where it can be tested: the
helper picks channels (dropping the DualSense's HD-haptics lanes 3/4, which
never cross the wire), and satellite rate-converts, because the DualShock 4 v2
persona runs 32 kHz out and 16 kHz in exactly like the hardware it impersonates
and a decimation without a lowpass would fold everything above 8 kHz into the
voice band. The DualSense mute button rides `wButtons` 0x0800 into input byte 9
bit 0x04, and the game's mute-lamp writes come back through the existing output
ring. The catalog's ds4 `emulates.usb` hint now lists both hardware revisions
(054c:05c4 and 054c:09cc): ViGEm materializes the v1 identity, HIDMaestro the
v2, and only the v2 carries the USB audio function the new feature slugs
describe.

Honesty, not polish: an audio-carrying persona is served over HIDMaestro's
bundled WHLK-certified usbip-win2 kernel USB transport, which installs the
first time such a controller is created. Satellite's Windows path was described
as user-mode throughout; that was true of input and is now stated as being true
of input only, in README.md, installer.iss (component description and the
components-page prompt), docs/architecture.md and SECURITY.md. The new
`controllerAudio` setting (on by default, Settings > Controller audio in the
dashboard, persisted in config.json) is the off switch, and with it off the
transport is never installed. `GET /api/server/capabilities` reports it per
backend as `audio`, next to `kernelMode`, which keeps describing the input
submit path and stays false. A refused composite falls back to the plain
persona rather than failing the plug: a pad without audio beats no pad.

Controller audio, codec and jitter window: the two audio paths the wire
contract described now carry samples. Inbound MIC_AUDIO frames go through a
2-frame reorder window keyed on the wrapping `seq` and into an Opus decoder,
which recovers a single lost packet from the in-band FEC copy the next packet
carries and conceals the rest; outbound speaker PCM is re-framed to exact 20 ms
windows (a backend hands over batch boundaries, not codec boundaries), encoded,
and sent with a per-controller wrapping sequence. Both codecs are created on a
controller's first audio frame and released with the pad, so a slot that never
carries audio never pays for one. libopus joins libsodium and OpenSSL as a
required dependency on every platform; the core stays free of it behind an
injected factory, the same arrangement that keeps HKDF out of the core.

Controller audio, wire contract and server plumbing (protocol 2, extended in
place before 2.0.0): the emulated pad's OWN audio endpoints now have a protocol.
New UDP messages MIC_AUDIO 0x0012 (client to server, mono 48 kHz, one 20 ms Opus
packet per frame), SPEAKER_AUDIO 0x0013 (server to client, stereo) and MIC_LED
0x0014 (mute-lamp state, coalesced like LIGHTBAR), each `ctrlIdx(1) + seq(u16 BE)`
framed and gated on new descriptor caps `mic` / `speaker`. The streams are lossy by
design: no acks, no retransmits, Opus in-band FEC plus PLC conceal loss, and `seq`
only marks gaps and late frames inside a 2-frame reorder window. Mute is the
client's to enforce, so muted means zero mic packets on the wire; `wButtons` bit
0x0800 (the one free bit in the XINPUT-shaped word) carries the DualSense mic-mute
button so host-side software can still see the state. The UDP datagram ceiling grew
from 256 to 1500 bytes in both directions to fit an Opus packet inside one Ethernet
MTU. Catalog types and the `backends` array advertise the `mic`/`speaker` feature
slugs for the two Sony types via HIDMaestro, which is the only backend that can
materialize a pad carrying real audio endpoints. The codec, the jitter window and
the HIDMaestro composite personas land in the following changes.

Controller-feedback return paths (protocol 2, extended in place before 2.0.0):
new UDP messages TRIGGER_EFFECTS 0x0010 (raw DualSense adaptive-trigger
blocks, forwarded verbatim from the game's output report) and PLAYER_LEDS
0x0011 (player-indicator bitmask), each gated on new descriptor caps
`triggerEffects` / `playerLeds`. HIDMaestro is the source (it hands back the
game's raw DS5/Switch output reports); the DS5 decode also gains the
documented valid_flag1 lightbar gate and the player-LED byte, and the Switch
decode picks up subcommand 0x30 player lights. Catalog types and the
`backends` array advertise the two new feature slugs (dualsense:
triggerEffects + playerLeds, switchpro: playerLeds).

Second Windows gamepad backend: HIDMaestro (user-mode UMDF2) alongside — not
replacing — ViGEmBus. Windows now offers all four controller types (DualSense
and Switch Pro materialize via HIDMaestro, with motion; Xbox 360 / DualShock 4
keep preferring ViGEm's kernel path and fall back to HIDMaestro when ViGEmBus
is absent). Satellite runs with either driver, both, or none.

Protocol (additive, protocol 1): `GET /api/server/capabilities` and
`GET /api/backend/status` gain a `backends` array (id, vendor, kernelMode,
availability, per-type feature + latency tiers); the singular `backend` object
is unchanged and now reports the preferred-available backend. New backend id
`hidmaestro` with error codes `DRIVER_MISSING` / `HELPER_MISSING`; new
catalog motion requires code `"hidmaestro>=1.7"`. The Windows catalog now
offers ids 2 (dualsense) and 3 (switchpro).

Installer: new optional-but-default "HIDMaestro driver" component
(`satellite-hm-helper.exe`, driver deploys at setup with no reboot), with
`/HIDMAESTRO=auto|bundled|skip` and `/REMOVEHIDMAESTRO=yes|no|auto` switches
mirroring the ViGEmBus ones.

Build system: local builds and CI now run the same rails. Every CI lane's
configure line lives in `CMakePresets.json` (`windows-mingw`, `linux`,
`macos`, `windows-msvc`, plus debug variants), the workflows call the presets
and the shared `scripts/check-format.sh` gate, and new scripts drive the same
presets locally: `scripts/install-deps.{ps1,sh}` (installs exactly CI's
toolchain), `scripts/build.{ps1,sh}` (`[debug|release] [test]`, `-Msvc` for
the hardened lane), `scripts/ci-local.{ps1,sh}` (every PR gate in CI's order;
`--allow-missing`/`-AllowMissing` downgrades a missing tool to a notice),
`scripts/build-installer.ps1` (now passes `/DMyAppVersion` from `/VERSION`
like the release workflow always did), `scripts/build-deb.sh` (CI's cpack
invocation) and `scripts/build-appimage.sh` (the recipe release.yml now
calls). The old root entry points forward to these. Fixes real drift:
`install-dependencies.bat` installed the UCRT64 toolchain while CI builds
MINGW64; the Windows lane now also carries warnings-as-errors like Linux and
macOS; `vcpkg.json` sat at 1.0.0 while `/VERSION` said 1.1.0 (now checked by
version-consistency.yml).

Crash reporting, with the same switch the Dish clients have. Satellite had
never transmitted anything, and on Linux and macOS it had no crash recorder
at all: a segfault died with whatever the distro's core-dump collector
happened to catch. Windows wrote a local minidump nobody was told about. This
adds Sentry behind two independent gates, because one is not enough. The
operator's switch (Settings, Diagnostics, "Share crash reports") is on by
default and turns off with one click, the same opt-out Dish for Android,
Windows and Linux ship, down to the wording, so one switch means one thing
across the family. Turning it off disarms the SDK immediately rather than at
the next restart, since withdrawing consent has to stop the next crash and
not the one after it. [`PRIVACY.md`](PRIVACY.md) is new and says exactly what
a report contains.

The second gate is the build. `SATELLITE_SENTRY_DSN` is empty in CMake and is
only ever filled in by `release.yml` from a repository secret, so a local
build, a PR build and a build from a fork (secrets are not exposed to forks)
carry no DSN and cannot transmit no matter what the switch says. The Sentry
environment is derived from `SATELLITE_RELEASE_VERSION`, which only the release
workflow sets, so `production` is not a label a developer build reaches by
accident -- and because it is only a label (`scripts/build-appimage.sh` sets
that variable when run by hand), the DSN is the gate that actually holds.
The release string uses the display version, so a `-dev` build cannot file
itself against a real release and mix unsymbolicated frames into genuine data.
`$SENTRY_DSN` still works as a developer escape hatch, and still respects the
switch.

What ships per platform. Windows takes the SDK from vcpkg with the crashpad
backend, whose handler is a separate process: CMake stages
`crashpad_handler.exe` beside `satellite.exe`, the installer ships it, and the
installer round-trip test asserts it, because without it Satellite starts,
runs, and captures nothing. Linux has no distro package for sentry-native, so
the release lanes build it from the hash-pinned 0.16.3 release bundle with the
in-process backend, and only when a DSN is present; a PR build or a source
build never pays for it, and `linux-ci.yml` compiles that path once with a
DSN that resolves nowhere so a release tag is not the first thing to try it.
Release builds keep debug information, upload it to Sentry with `sentry-cli`
when the `SENTRY_AUTH_TOKEN` secret exists, and strip it before packaging, so
nothing shipped carries symbols and the reports arrive readable.

Nothing about the local artifacts changes. On Windows the existing
`dumps\*.dmp` writer keeps running, and `dumpFilter` now chains to whatever
top-level filter was installed before it instead of swallowing the exception,
so the local dump and the Sentry report both see the crash rather than
whichever recorder armed last winning outright. Automatic session tracking is
turned off, because it defaults to on and a server meant to run unattended for
weeks should not report every start and stop to anyone; the crash is the
payload. PII is off too, but by not touching it: sentry-native does not send it
by default, and the setter that would change that exists only on Nintendo
Switch.
The status payload reports the opt-in and whether it actually armed as separate
fields, so a build with no DSN says so instead of claiming reports are going
somewhere they are not.

## 1.1.0

No protocol changes. Distribution release: every shipping platform now also
uploads its artifact under a version-less stable name (`SatelliteSetup.exe`,
`satellite-amd64.deb`, `satellite-x86_64.rpm`, `satellite-x86_64.AppImage`),
so `releases/latest/download/<name>` is a permanent link to the newest build.
The stable names are covered by SHA256SUMS and the cosign signatures like
every other asset, and they are a public API: download pages link them, so
they must not be renamed or dropped.

## 1.0.1

No protocol changes. Packaging release: distro-native .deb/.rpm builds,
install smoke tests, Windows installer round-trip in CI, a signed pacman
repository beside the APT and DNF ones, and AppImage zsync self-updates.

## 1.0.0: control-plane rewrite (protocol 1)

Clean-break rewrite of the client ↔ server control plane. Nothing of the old
wire had shipped; there are no legacy paths and no dual-protocol support.

### Protocol

- Control plane is now HTTPS REST, declarative full-state: `PUT
  /api/connections` upserts the complete desired topology keyed on deviceId;
  the server converges and returns applied state. `connectionId` is stable
  across reconnects; `token` rotates per PUT. Full CRUD: session GET
  (reconcile) / DELETE, per-controller `PUT/DELETE
  /api/connections/{id}/controllers/{idx}`.
- UDP is data-plane only. Deleted opcodes 0x0004 ADD / 0x0005 REMOVE /
  0x0006 ACK / 0x0007 SERVER_STATUS / 0x0008 TYPE / 0x000E CAPS_UPDATE and
  all ACK machinery. UDP can no longer mutate topology.
- Heartbeat ack 0x0003 enriched: backend status + session `epoch` +
  active-controller bitmap, so involuntary server-side topology changes
  self-heal within one heartbeat (client GETs + re-PUTs).
- New best-effort session-close notify 0x000F (reasons: shutdown, kicked,
  replaced, unpaired), sent encrypted before teardown.
- Per-session keys: `sessionKey = HKDF-SHA256(pairingKey, sessionSalt,
  token)`; nonce carries a direction byte; counters restart per session.
  Fixes cross-session and downstream nonce reuse on the long-lived key.
- Every authenticated REST call requires `hmacProof =
  HMAC-SHA256(pairingKey, "satellite-proof:" + deviceId)`. A diverged key
  now fails at REST time with a terminal 401 instead of silent UDP churn.
- Deleted the PIN-free already-paired re-pair short-circuit (key
  exfiltration by any LAN actor knowing a deviceId). Re-pair requires a
  fresh PIN or hmacProof of the current key (key rotation).
- New `DELETE /api/pair` (client self-unpair). Unpair (admin or self)
  closes any live session for the device.
- New read-only `GET /api/catalog` (+ `/api/catalog/images/{slug}`):
  localized controller-type catalog (en, es, fr, de, bs, pt-BR) +
  machine-readable host-feature inventory; ETag per (version, locale).
  `GET /api/server/capabilities` now documents dynamic state
  (protocolVersion, serverVersion, maxControllers, backend, motion).
- Host features: session PUT requests `hostFeatures` (v1: `mouseControl`);
  grants ride in the response; streams for ungranted features are dropped.
- Touchpad routing mode moved from the paired device to the controller
  descriptor (client-owned, single writer). The admin touchpad-mode setter
  is gone on both surfaces.
- `protocolVersion` (1) in every pairing/session request/response; 409 on
  mismatch.

### Server behaviour

- Transactional replug on controller type-family changes: the new target is
  plugged on a fresh serial before the old is unplugged; a plug failure
  leaves the old pad untouched and reports `replugFailed` in the response.
- Observable unplug: the backend reports whether removal was accepted;
  unconfirmed unplugs quarantine the serial until the bus closes.
- Serial allocation is round-robin (no instant reuse of a just-freed serial
  while its PnP removal may be in flight); `ensureBusOpen` on every
  reconfigure path.
- REST-open liveness grace (15 s) so half-open sessions surface client-side
  instead of flapping through the reaper.
- Fixed a deadlock between unplug and the backend's rumble/lightbar
  notification workers: unplug joins the worker while holding the session
  lock, so the backend→service callbacks now take it with try_lock and drop
  the frame when contended (safe: both streams are coalesced and
  re-notified, so a dropped frame self-heals).
- `PairedDevice` is copied by value under the config lock in every client
  route (fixes a use-after-unlock).
- Dashboard: one device-centric list (paired + live state chips) instead of
  parallel Connections/Paired Devices sections; virtual-controller rows are
  tagged when their session is not responding; `pluggedIn` reflects adapter
  truth, not `serialNo > 0`. Admin unpair is `DELETE /api/devices/{id}`.

### Docs

- `docs/contract.md` is the single protocol source of truth; it replaces
  `docs/protocol.md`, `docs/connection-api.md` (this repo) and
  `docs/wire-format.md` (dish-android).
