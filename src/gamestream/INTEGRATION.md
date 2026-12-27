<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->

# Clean-Room GameStream / Sunshine / Apollo / Vibepollo Host Integration Guide

This module (`src/gamestream/`) is 100% self-contained, LGPL-3.0-or-later clean-room C++20, and introduces zero dependencies on `src/core/` internals.

## 1-Call Wiring into `satellite` (`main` / `ScreenService`)

1. Implement the three clean port bridges in `src/app/`:
   - `IGameStreamAppCatalog` -> delegates to `ScreenService` / `AppTable` / offline artwork loader.
   - `IGameStreamMediaBridge` -> delegates `startSession` / `applyStreamParams` to `ScreenService` + `SatelliteVDisplay` (passing Apollo `virtualDisplay`, `doubleRefresh`, `scaleFactor`, HDR10, codec, and surround channels), and routes `onVideoFeedback` (`0x5502` FEC/LTR, `0x0301` RFI, `0x0302` IDR) to `ScreenSender` / `BitrateController` / NVENC 3-slot LTR.
   - `IGameStreamInputBridge` -> forwards `GamepadState`, `ControllerArrivalEvent`, `ControllerTouchpadEvent`, `ControllerMotionEvent`, `ControllerBatteryEvent`, keyboard, UTF-8, rel/abs mouse, scroll, touch, pen, and permission-gated clipboard directly to Satellite's free virtual gamepads (`ViGEm` / `HIDMaestro` / `uinput` / `macHID`) and `PointerWorker` / KBM injector.

2. Instantiate `GameStreamHost` alongside `ScreenService` with an isolated directory (`<configDir>/gamestream/`):
   ```cpp
   satellite::gamestream::GameStreamHostOptions opts;
   opts.identity.hostName = hostName;
   opts.identity.uniqueId = machineId;
   opts.identity.macAddress = primaryMac;
   opts.identity.localIp = primaryIpv4;
   opts.isolatedTrustDir = configDir / "gamestream";

   satellite::gamestream::GameStreamHost gsHost(opts, &appCatalogBridge, &mediaBridge, &inputBridge);
   gsHost.start();
   gsHost.setEnabled(config->gamestreamHost); // default false (LAN compatibility mode)
   ```

3. Forward encoded frames & 5 ms PCM from `ScreenService` when a GameStream session is active:
   - `gsHost.sendVideoFrame(...)` (zero locks, zero heap allocations)
   - `gsHost.sendAudioPcm5ms(...)` (zero locks, zero heap allocations)
   - `gsHost.pushRumble(...)`, `pushTriggerRumble(...)`, `pushAdaptiveTriggers(...)`, `pushPlayerLeds(...)`, `pushRgbLed(...)`, `pushHdrMode(...)` (lock-free SPSC ring)

4. Wire admin config/UI actions (`routes_admin.cpp`):
   - `gamestreamHost` toggle -> `gsHost.setEnabled(val)`
   - Open pairing PIN / Apollo OTP window -> `gsHost.openPairingWindow(pin)` / `gsHost.openOtpPairingWindow(pin, pass)`
   - Client list / Apollo permissions / unpair -> `gsHost.clients()`, `gsHost.setClientPermissions(uuid, mask)`, `gsHost.unpairClient(uuid)`

## CMake Integration

The `satellite_gamestream` static library target and all five `test_gamestream_*` unit/integration tests are declared in one self-contained block at the end of `CMakeLists.txt`. Linking `satellite_gamestream` into the `satellite` executable is a single `target_link_libraries(satellite PRIVATE satellite_gamestream)` line.
