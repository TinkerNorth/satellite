<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->

# Clean-Room GameStream / Sunshine / Apollo / Vibepollo Host Integration

This module (`src/gamestream/`) is a self-contained, LGPL-3.0-or-later clean-room C++20 GameStream host front end (`satellite_gamestream`), wired end-to-end into `satellite` via `src/gamestream/gs_satellite_adapter.{h,cpp}`.

## Architecture & Wiring

1. **Core Hook (`src/core/gamestream_hook.h` & `src/net/route_services.h`)**:
   - `satellite::IGameStreamHostPort` decouples `src/core/` and `src/net/` from `src/gamestream/`.
   - `RouteServices::gamestream` is registered in Windows (`src/platform/windows/main.cpp`), Linux tray & headless (`src/platform/linux/main.cpp`), and macOS (`src/platform/macos/main.mm`).
   - Off by default (`Config::gamestreamHost == false`): binds zero sockets and emits zero `_nvstream._tcp` mDNS announcements until explicitly enabled.

2. **Concrete Adapter (`src/gamestream/gs_satellite_adapter.{h,cpp}`)**:
   - Implements `satellite::IGameStreamHostPort` (`start`, `stop`, `status`, `submitPin`).
   - Bridges `IGameStreamAppCatalog` onto `ScreenService::library()` and offline `ScreenService::appArt()`.
   - Bridges `IGameStreamMediaBridge` and `screen::IExternalMediaSink` onto `ScreenService`'s capture/encode, virtual display (`VirtualCapture`), Apollo double-refresh (`RefreshMultiplier::X2`), HDR10, 5 ms audio, and ABR/LTR feedback paths with zero locks and zero steady-state heap allocations on the media hot path.
   - Bridges `IGameStreamInputBridge` onto `SessionService::allocateExternalController()` / `IGamepadPort` for virtual controllers, Windows VK -> USB HID keyboard injection, UTF-8 text, relative/absolute mouse, multi-touch, pen, permission-gated clipboard, and lock-free rumble / RGB LED / DualSense adaptive triggers / player LED return paths.

3. **Admin API (`src/net/routes_admin.cpp`)**:
   - `POST /api/config` toggles `gamestreamHost` and applies `gamestreamHttpPort` / `gamestreamAllowDoubleRefresh` live.
   - `GET /api/gamestream/status` returns live compiled/enabled/running/ports/pairedClients/activeSessions status.
   - `POST /api/gamestream/pin` opens a 120-second single-guess-burn GameStream pairing window.

4. **Isolated Trust Store**:
   - Stores GameStream RSA-2048 identity and paired client records under `<configDir>/gamestream/`, strictly isolated from Satellite's Dish `config.json` and TLS identity.

5. **CMake & Test Targets**:
   - `satellite_gamestream` static library linked into `satellite` alongside `src/gamestream/gs_satellite_adapter.cpp`.
   - CTest suites: `test_gamestream_pairing`, `test_gamestream_http`, `test_gamestream_rtsp`, `test_gamestream_media`, `test_gamestream_control`, and `test_gamestream_adapter`.
