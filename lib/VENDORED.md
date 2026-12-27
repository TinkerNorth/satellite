# Vendored third-party components

Source-of-truth inventory for components vendored under
`satellite/lib/` and `satellite/vigem/include/`. Ecosystem scanners
(OSV-Scanner, Dependabot, Trivy) cannot deduce these by reading the
source tree, so we maintain this file by hand, and
`scripts/vendored-osv-lockfile.sh` hands OSV-Scanner the upstream commit
each block's `Upstream` and `Pinned-commit` resolve to.

Each component MUST list:

- **Component**: human-readable name
- **Upstream**: canonical repo URL
- **Pinned-commit**: 40-char SHA or release tag we vendored from
- **Last-vendored**: YYYY-MM-DD (must be within 90 days; CI fails otherwise)
- **License**: SPDX identifier
- **Notes**: any local modifications

If you bump a component, update its block here in the same PR. The
`vendored-freshness` job in `.github/workflows/security.yml` enforces
the 90-day freshness window.

---

## cpp-httplib (`lib/httplib.h`)

- Component: yhirose/cpp-httplib
- Upstream: https://github.com/yhirose/cpp-httplib
- Pinned-commit: v0.67.0
- Last-vendored: 2026-11-23
- License: MIT
- Notes: vendored as a single header, byte-identical to the upstream tag
  (modulo CRLF in the working tree; git stores it LF). No local
  modifications. Used by `src/net/webserver.cpp` and the `src/net/routes_*`
  handlers. v0.51.0 -> v0.56.0 review (2026-09-20): `Headers`/`Params` are
  now an insertion-ordered container (still `find`/`end`/`->second`, which is
  all `routes_client.cpp` uses, and still constructible from an initializer
  list, which the route tests use); regex routes refuse paths longer than
  `CPPHTTPLIB_REGEX_ROUTE_PATH_MAX_LENGTH` (256) and ours carry a short
  connection id and a slot index; the SSE provider in `routes_admin.cpp`
  writes on every tick and returns false when a write fails, so the new
  no-progress rule for content providers never trips; `Error` values shifted
  and are not used numerically; `CPPHTTPLIB_NO_EXCEPTIONS` is still honoured.
  v0.56.0 -> v0.58.0 review (2026-09-29): the 0.57.0 server fixes come along
  (a chunk-size line may carry nothing but a chunk-ext, which closes a
  request-smuggling gap, and both the declared and the received trailers are
  capped), as does 0.57.1's check that a client method is a token; an OpenSSL
  connection now sends `close_notify` without waiting for the peer's, so an
  idle keep-alive client no longer holds a worker or `Server::stop()`;
  `100 Continue` now waits until the body is read and WebSocket upgrades run
  `pre_request_handler`, and Satellite has no `Expect` handler and no
  WebSocket route. No API Satellite calls changed. Re-checked 2026-09-30:
  v0.58.0 is still the newest release and the header is byte-identical to
  the tag's.
  v0.58.0 -> v0.67.0 review (2026-11-23): nine releases, every note read.
  The ones that reach Satellite: on Windows a junction or symbolic link inside
  a mount point no longer serves a file outside it (0.67.0, #2670), and the
  dashboard is served through `set_mount_point("/", ...)`; a mount point now
  serves only canonical paths and refuses segments ending in `.` or a space
  (0.63.0, 0.64.0), which no dashboard file has; the request line is read
  strictly and an HTTP/1.1 request without `Host` gets 400 (0.62.0), which
  every browser and every Dish client sends; a content setter replaces an
  earlier `Content-Type` and the library works out `Content-Length` itself
  (0.62.0), and no route sets either by hand; an exception handler that sets
  no status answers 500 (0.64.0), and Satellite installs none. The client
  side changes (redirect parameters, kept-alive reuse, stale
  `Content-Length`) do not reach Satellite, which uses only the server
  classes (`git grep httplib::Client` finds nothing in `src/`). No API Satellite calls changed or was
  deprecated; `set_hostname_addr_map()` (deprecated in 0.64.0) is not used.
  No GitHub security advisory is open against a release after v0.58.0. The
  header is byte-identical to the v0.67.0 tag (commit 7800c3dc).

## nlohmann/json (`lib/nlohmann/json.hpp`)

- Component: nlohmann/json
- Upstream: https://github.com/nlohmann/json
- Pinned-commit: v3.12.0
- Last-vendored: 2026-11-23
- License: MIT
- Notes: vendored as the single-header amalgamation. No local modifications.
  Used project-wide via `src/core/json.h` for response building and request /
  config / GitHub-API parsing. Re-checked 2026-09-30: v3.12.0 is still the
  newest release and the header is byte-identical to its `json.hpp` asset.
  Re-checked 2026-11-23: v3.12.0 is still the newest release, and
  `json.hpp` is byte-identical to the tag's `single_include/nlohmann/json.hpp`.

## libsodium (`lib/libsodium/`)

- Component: jedisct1/libsodium
- Upstream: https://github.com/jedisct1/libsodium
- Pinned-commit: 1.0.22-RELEASE
- Last-vendored: 2026-11-23
- License: ISC
- Notes: bundled MinGW prebuilt archives (`libsodium-mingw.tar.gz`,
  `libsodium-win32/`, `libsodium-win64/`) consumed by the Windows
  toolchain. Linux + macOS link against the system package.
  `libsodium-mingw.tar.gz` is the release asset
  `libsodium-1.0.22-mingw.tar.gz` from the 1.0.22-RELEASE GitHub release,
  SHA-256 `1d99e0afaf27bce664249232e9dc628ae6bb7b49f0ab53ad6db372b028a35d9d`,
  minisign-verified against the libsodium release key
  (`RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3`), and the two
  directories are its contents unpacked. Until 2026-09-20 the archive was a
  2026-04-16 rebuild of the same version (identical headers, different
  `libsodium.a`/`libsodium-26.dll` bytes); it was replaced with the tagged
  release bytes so the pin names what is actually here. Re-checked
  2026-09-30: 1.0.22 is still the newest release, the archive's SHA-256 is
  the one above, and the two directories are its contents (the working
  tree's line endings aside, which git normalises). Re-checked 2026-11-23:
  1.0.22 is still the newest release, the minisign signature verifies, the
  archive's SHA-256 is the one above, and both directories equal its
  contents.

## ViGEm Bus Driver SDK (`vigem/include/ViGEm/`)

- Component: ViGEm/ViGEmClient (the SDK submodule of nefarius/ViGEmBus)
- Upstream: https://github.com/ViGEm/ViGEmClient
- Pinned-commit: v1.21.222.0 (driver ABI targeted: ViGEmBus v1.22.0)
- Last-vendored: 2026-11-23 (upstream archived 2023-09-08 at b66d02d; each
  re-stamp is a check that nothing moved upstream, and nothing has)
- License: MIT
- Notes: **not** a verbatim upstream copy — a hand-maintained minimal
  subset of `include/ViGEm/Common.h` and `include/ViGEm/km/BusShared.h`,
  reduced to the IOCTLs and structs needed to talk to ViGEmBus directly
  via `DeviceIoControl`, plus local corrections that upstream does not
  carry (notably: the extended DS4 report is submitted through
  `IOCTL_DS4_SUBMIT_REPORT` 0x202 and dispatched by buffer size — there
  is no `_EX` submit IOCTL; the 0x205 code is retained only as an unused
  historical note). **Do not "refresh" these by copying upstream over
  them** — that would silently reintroduce the motion-data bug. Re-verify
  by diffing intent, not bytes. The runtime driver itself is installed by
  ViGEmBus's own installer on the user's machine; we ship no driver code.
  Review (2026-09-29) against the header ViGEmBus v1.22.0 builds with (its
  `sdk` submodule, ViGEmClient cb8c9f4, whose `BusShared.h` is the same blob
  as v1.21.222.0's and b66d02d's): the two notification requests had drifted
  from it. `IOCTL_DS4_REQUEST_NOTIFICATION` is write-only (the driver's DMF
  table matches the whole code, access bits included, and failed the
  read-write code we sent, so DS4 rumble and lightbar never came back),
  `XUSB_REQUEST_NOTIFICATION` carries `LargeMotor, SmallMotor, LedNumber` (we
  read the LED slot as the small motor), and the DS4 notification carries the
  small motor first. `test_vigem_adapter` now pins every IOCTL code, both
  notification sizes and both layouts.
  Re-checked 2026-11-23: ViGEmClient is still archived (last push
  2023-09-08), v1.21.222.0 is still its newest tag and ViGEmBus v1.22.0 its
  driver's newest release, so the header this subset is diffed against has
  not moved and the 2026-09-29 review above still holds.

## HIDMaestro shared-memory protocol (`src/platform/windows/hidmaestro_wire.h`)

- Component: hifihedgehog/HIDMaestro (driver shared-memory + report contracts)
- Upstream: https://github.com/hifihedgehog/HIDMaestro
- Pinned-commit: v2.4.3
- Last-vendored: 2026-12-27
- License: MIT
- Notes: not copied source — a hand-written re-statement of the driver's
  shared-memory contract (`driver/driver.h` `HIDMAESTRO_SHARED_INPUT` /
  `HIDMAESTRO_SHARED_OUTPUT` and `SharedMemoryIO.cs`): section layouts,
  seqlock discipline, output-ring geometry and Source codes, plus the
  per-profile report byte layouts in `hidmaestro_report.h`
  (xbox-360-wired, dualshock-4-v2, dualsense, switch-pro) and the Sony
  calibration scale (16 LSB/deg/s, 8192 LSB/g) the SDK's
  `profiles/models/sony-dualsense.json` and `sony-dualshock4.json` answer.
  The input and output layouts carry NO version field (v2.0.0 put one in a
  separate per-controller `Global\HIDMaestroVersion<N>` section, the 64-byte
  `HIDMAESTRO_VERSION_INFO` of `driver/hm_contract.h`), so a pin bump
  REQUIRES diffing those upstream files against the constants here
  (`test_hidmaestro_wire` / `test_hidmaestro_report` pin them; the section
  sizes 362 / 16904 are the runtime layout check). This backend reads the
  version section, through a read-only handle the helper duplicates, before
  its first frame and on every 100 ms maintenance tick after;
  `src/core/hidmaestro_version.h` restates the struct and the policy and
  `test_hidmaestro_version` pins both, and the helper's `IdentityTags`
  restates the SDK's internal `DeviceIdentity` tag and `SdkTimeoutScale` its
  `TimeoutScale` rule, so a bump diffs `driver/hm_contract.h`,
  `DeviceIdentity.cs` and `TimeoutScale.cs` too. `verify-helper-sdk.ps1`
  runs `satellite-hm-helper.exe check-sdk`, which holds `IdentityTags` to the
  SDK's `DeviceIdentity` by reflection, the SDK version `SharedMemoryIO`
  writes into the section to `driver_pins.h`, the header's section size,
  offsets, layout and protocols to `SharedMemoryIO`'s constants, the XUSB
  companion the helper reads off each profile to the SDK's own resolution of
  it, the driver the SDK's embedded INF installs to the releases
  `driver_pins.h` verifies, and `SdkTimeoutScale` to `TimeoutScale.Factor`
  in child processes under each rule, and fails when a reflection target is
  gone. The device watch restates how the SDK names every devnode a
  controller owns, names the SDK hands out nowhere (helper `DevnodeIds`): the
  parent under `ROOT\HIDClass`, the profile's `ROOT\VID_xxxx&PID_yyyy&IG_00`
  enumerator, or (for classic Bluetooth profiles such as `switch-pro`, since
  `v2.4.2` #80) `ROOT\{00001124-0000-1000-8000-00805f9b34fb}_VID&0002<vid>_PID&<pid>\<token>`,
  the XUSB companion `SWD\HIDMAESTRO\<token>`, and a composite's
  USB device under the serial `HM` + the token's low 48 bits
  (`DeviceIdentity.SyntheticSerial`), the one a persona without its own
  serial is served, and a composite's HID and USB-audio functions by their
  setup classes. check-sdk holds what reflection reaches, for every profile
  Satellite plugs: the parent's enumerator in the SDK's create plan
  (`PresentationPlan.Of`), whether the plan makes a companion, the companion's
  `SWD\HIDMAESTRO\` prefix as the literal that the `DeviceOrchestrator`
  method creating the software device (`SwdDeviceFactory.Create`) loads, and
  `SyntheticSerial`. How the parent's id is
  put together (`ROOT\<enumerator>\<token>`, DeviceNodeCreator.cs:130) and
  that its first child is its HID collection are restated from the SDK and
  Windows, not checked, and `selftest` finds every one on hardware. So a bump
  diffs `PresentationPlan.cs`, `DeviceNodeCreator.cs`,
  `DeviceOrchestrator.cs`, `DeviceIdentity.cs` and
  `Usbip/UsbDescriptorSet.cs` too. A driver release joins `SATELLITE_HIDMAESTRO_VERIFIED_DRIVER_RELEASES`
  once its driver diff from a listed release has been reviewed for anything
  that touches the input or output sections, their seqlock, their events,
  `SeqNo` or the signal gate, and the helper's `selftest` has passed on
  hardware running it. `Global\HIDMaestroSignal<N>` is now mapped read-write
  on UMDF2 native-write pads for the lock-free signal gate
  (`hidmaestro_wire.{h,cpp}`, verified against `SharedMemoryIO.cs` by
  `check-sdk`); `InputAck` and remove events stay unopened. The runtime
  driver itself deploys via the bundled
  `satellite-hm-helper.exe` from the hash-pinned release zip (see
  `redist/README.md`); we ship no driver code.
  v2.3.0 -> v2.4.3 (2026-12-27), diffed tag to tag: `driver/hm_contract.h`
  and `driver/companion.c` are untouched. `driver/driver.h` and
  `driver/driver.c` added wide frames (`Global\HIDMaestroWideFrames<N>`,
  `CAP_WIDE = 0x04` -> `DriverCapabilities = 0x07`), a per-ID polled
  `IOCTL_UMDF_HID_GET_INPUT_REPORT` cache, and PID usage-page gating, with
  zero changes to `HIDMAESTRO_SHARED_INPUT` (362 B),
  `HIDMAESTRO_SHARED_OUTPUT` (16904 B), `HIDMAESTRO_VERSION_INFO` (64 B), or
  `HIDMAESTRO_SIGNAL` (256 B). `driver/hidmaestro.inf` and
  `driver/hidmaestro_xusb.inf` bumped to `2.4.3.2031` (`12/24/2026,2.4.3.2031`);
  `SATELLITE_HIDMAESTRO_VERIFIED_DRIVER_RELEASES` is `"2.1.0,2.4.3"` so
  machines upgrading Satellite while `2.1.0.1716` is still installed keep
  zero-warning verified pad operation until they upgrade.
  `PresentationPlan.cs` moved classic Bluetooth profiles (`switch-pro`) onto
  `{00001124-0000-1000-8000-00805f9b34fb}` (#80). `TimeoutScale.cs` is
  unchanged (the NaN guard is still required).
  `UsbipDriverInstaller.HubFilter.cs` added scoped `usbip2_filter.sys` (#76,
  attached only to HIDMaestro's own USB/IP root hub, never physical USB 3
  root hubs). All seven copied catalog profiles are byte-identical to v2.3.0;
  `xbox-360-wired.json` updated display/joystick names only.
  v2.1.0 -> v2.3.0 (2026-11-23), diffed tag to tag in a full clone:
  nothing under `driver/` changed, `driver.h`, `hm_contract.h` and both INFs
  included, so the section sizes (362 / 16904), offsets, seqlock, events
  and the version section hold, and the embedded driver is still the 2.1.0
  release's `2.1.0.1716` (release notes: byte-identical driver files), which
  is why `SATELLITE_HIDMAESTRO_VERIFIED_DRIVER_RELEASES` stays "2.1.0" while
  the SDK pin moves. `SharedMemoryIO.cs` changed no constant, offset or size
  (the PID force-feedback seqlock now takes a lock, and USB/IP delivery
  helpers were added; Satellite uses neither). `DeviceIdentity.cs`,
  `TimeoutScale.cs`, the `sony-*` models and both devnode name forms
  (`ROOT\{enumerator}\{token}`, `USB\VID_xxxx&PID_xxxx\{serial}`) are
  unchanged. The seven catalog profiles changed: the six Sony files gain
  `extendedReport.alwaysArmed`, read only by the SDK's own `SubmitState`
  codec, which the helper does not use for them; both Edge files declare
  bytes 49 to 52 (`activeProfile` and three constants) with the same
  `inputDefaults`, which `DS5_EDGE_INPUT_DEFAULTS` already carries;
  `switch-pro` changes only its `notes`. 2.2.0 added the `sinput` profile
  and 2.3.0 the USB/IP backend choice and ARM64; Satellite is x64 and names
  no backend, so `HMBackend.Auto` keeps it on the UMDF2 driver. Not run for
  this bump: `satellite-hm-helper.exe selftest` on hardware, which the
  maintainer runs before the release that ships it.
  v1.9.2 -> v2.1.0 (2026-11-01): `HIDMAESTRO_SHARED_INPUT` and
  `HIDMAESTRO_SHARED_OUTPUT` are byte-identical (362 / 8 + 64 x 264) and
  every Source code is the same, so the wire pins hold. What moved is
  around the sections. The driver holds no device code: a Sony pad's
  calibration, pairing and firmware answers come from the profile's model,
  compiled by the SDK at create and served only to a controller the SDK
  created, and the stub the 1.9.2 driver answered (+/-10000 everywhere, so
  20 LSB/deg/s and 10000 LSB/g) became the identity table (+/-8000 gyro,
  +/-8192 accel, speed 500), so `sonyGyroFromWire` / `sonyAccelFromWire`
  replace the old x40000/32767. The Switch Pro handshake, SPI image and
  0x30 stream run in the SDK's protocol host from a 48-byte state block
  (the body `packSwitchBody` already produced), so the helper relays
  Satellite's block to `SubmitRawReport` instead of letting Satellite write
  the section; the catalog's simple report (0x3F) goes out on change only,
  which leaves an idle pad silent and makes Steam's SDL2-era Switch driver
  drop it after three seconds, so the helper's `satellite-switch-pro` copy
  sends it on the 15 ms clock instead, as the 1.x driver did before a
  handshake. The six Sony profiles the helper copies carry a `stream` (4 ms,
  1 ms on the two Edge profiles), an SDK idle repeat that writes the input
  section whether or not anything was submitted; the helper ships copies
  without it. Every copy is cut at publish from the hash-pinned catalog file
  at the tag (`helper/hidmaestro-core` `SatelliteProfiles`, see
  `redist/README.md`) and loaded back through the SDK, not exported from
  it: upstream confirmed on #141 that the SDK's serializer cannot
  round-trip `protocol`, `stateBlock`, `inputReports` or
  `liveFeatureReports`, and that the DLL embeds the repository's
  `profiles/` folder as it is. A controller's sections sit at the SDK's
  transport index (`HMController.TransportIndex`), which is the slot only
  while no other program holds that number. `RemoveAllVirtualControllers`
  now removes the devices of exited programs only, `InstallDriver` upgrades
  in place or beside a running program's older driver and never downgrades
  (`HMContext.LastDriverInstall`), and `HMUninstall.Run` is the removal,
  refused while another HIDMaestro program runs. The SDK's own driver INF is
  2.1.0.1716 (`driver_pins.h`); 2.0.0 to 2.0.3 share 2.0.0.2201 and a 2.0.x
  SDK runs on the 2.1.0 driver. `satellite-hm-helper.exe selftest`, run
  elevated, checks the idle repeat, the stream-free copies, the Switch Pro
  state block and the section names against the installed driver.
  v1.7.0 -> v1.9.0 (2026-09-20): `driver/driver.h` and
  `Internal/SharedMemoryIO.cs` changed only in comment punctuation; every
  offset, size, ring constant and Source code is the same, so the pins here
  are unchanged and the compatibility review is the diff itself.
  v1.9.0 -> v1.9.2 (2026-10-04): the upstream compare touches nothing under
  `driver/` and not `Internal/SharedMemoryIO.cs`, and the only profile that
  moved is `valve/steam-controller-2.json`, which this backend never plugs,
  so every pin here still holds. What changed is beside the contract: the
  bundled USB transport for the composite personas is usbip-win2 0.9.8.1
  (was 0.9.7.5), the client speaks the 0.9.7.x, 0.9.8.0 and 0.9.8.1 request
  formats, and the SDK's own driver INF is 1.8.1.2248 (`driver_pins.h`).

## nv-codec-headers (`lib/nvenc/nvEncodeAPI.h`)

- Component: FFmpeg/nv-codec-headers (NVIDIA Video Codec SDK C header)
- Upstream: https://github.com/FFmpeg/nv-codec-headers
- Pinned-commit: n11.1.5.4
- Last-vendored: 2026-12-25
- License: MIT
- Notes: vendored as `include/ffnvcodec/nvEncodeAPI.h`, byte-identical to the
  `n11.1.5.4` tag (commit `85f332a190555b56a1d5d4c070a076c871c0dcea`). No local
  modifications. Used on Windows by `src/platform/windows/screen/nvenc_encoder.cpp`
  to load `nvEncodeAPI64.dll` from System32 at runtime. API 11.1 is the oldest
  NVENC interface carrying P1-P7 presets, ultra-low-latency tuning,
  `enableFillerDataInsertion`, `zeroReorderDelay`, `repeatSPSPPS`, VUI colour
  fields and `NvEncReconfigureEncoder`, targeting NVIDIA Windows driver 471.41
  and newer.

## AMD AMF (`lib/amf/`)

- Component: GPUOpen-LibrariesAndSDKs/AMF (Advanced Media Framework C++ headers)
- Upstream: https://github.com/GPUOpen-LibrariesAndSDKs/AMF
- Pinned-commit: v1.5.3
- Last-vendored: 2026-12-25
- License: MIT
- Notes: vendored subset of `amf/public/include/core/` and
  `amf/public/include/components/` (`ColorSpace.h`, `Component.h`,
  `ComponentCaps.h`, `PreAnalysis.h`, `VideoEncoderHEVC.h`, `VideoEncoderVCE.h`
  and their 18 transitive core headers), each file byte-identical to the `v1.5.3`
  tag (commit `57ee0cfb0e1a08d9041f77435653794c1b012be0`). No FFmpeg wrapper
  headers are included and no local modifications exist. Used on Windows by
  `src/platform/windows/screen/amf_encoder.cpp` against System32 `amfrt64.dll`.

## Intel libvpl (`lib/vpl/`)

- Component: intel/libvpl (Intel Video Processing Library C API headers)
- Upstream: https://github.com/intel/libvpl
- Pinned-commit: v2.18.0
- Last-vendored: 2026-12-25
- License: MIT
- Notes: vendored `api/vpl/*.h` C headers under `lib/vpl/vpl/`, byte-identical
  to the `v2.18.0` tag (commit `614c133fb0996eb3058af8ad297cbe7c8db01b31`). No
  local modifications. Used on Windows by
  `src/platform/windows/screen/vpl_encoder.cpp` together with Satellite's own
  hardened DriverStore registry loader (`src/core/screen/win_vpl_lookup.h`),
  which never searches `PATH`, the working directory or user environment
  variables.

## Google's Cast certificates (`src/net/cast_roots.cpp`)

- Component: chromium/openscreen
- Upstream: https://github.com/chromium/openscreen
- Pinned-commit: dd93959109fdb354d6dc247a5a3fe988344c5fb6
- Last-vendored: 2026-12-24
- License: BSD-3-Clause
- Notes: data that a Cast device's proof is judged by, and no code. The three
  certificates are the bytes of upstream's arrays under
  `cast/common/certificate/`, written as PEM: Cast Root CA
  (`cast_root_ca_cert_der-inc.h`, ends 2034-03-28), Eureka Root CA
  (`eureka_root_ca_der-inc.h`, ends 2032-12-12) and Cast CRL Root CA
  (`cast_crl_root_ca_cert_der-inc.h`, ends 2036-07-27). openscreen carries no
  revocation list, so the one beside them is Chromium's `kCastFallbackCRLs`
  (`components/media_router/common/providers/cast/certificate/cast_fallback_crl.h`
  at chromium/src 4d1ae855ba7a2d148afa6a8817976c6efa641f18, also
  `BSD-3-Clause`), byte for byte: Google signed it on 2023-08-04, it names 13
  keys and 2 ranges of serial numbers, and Satellite goes on applying it.
  `tests/fixtures/cast/` holds three device chains from
  `test/data/cast/common/certificate/certificates/`, unchanged.
  `test_cast_device_auth` pins the SHA-256 of each certificate, holds the list
  to Google's signature, and fails from 2031-12-13 on, a year before the first
  certificate ends. A re-check compares the three arrays and the list with
  upstream's newest and takes over what is new there: a further root is a
  device this program would refuse, a longer list a device it would trust.
