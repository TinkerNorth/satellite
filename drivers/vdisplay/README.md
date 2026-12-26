# SatelliteVDisplay (UMDF2 IddCx 1.9 / 1.10 Virtual Display Driver)

Clean-room LGPL-3.0-or-later Windows User-Mode Driver Framework 2 (`UMDF 2.33`)
Indirect Display Driver (`IddCx 1.9` / `1.10`) for Satellite D-95.

## Capabilities
- **OS Support:** Windows 11 22H2+ (build >= 22621); HDR10 10-bit PQ BT.2020 on
  IddCx 1.10 (Windows 11 23H2/24H2+), up to 1000 Hz on Windows 11 24H2+ (and
  H-scan clamped high refresh on 22H2–23H2).
- **Per-Client Stable Identity:** Generates a 256-byte VESA EDID 1.4 + CTA-861
  HDR Static Metadata block with deterministic serial (`0x53415400 | slot`) and
  product ID (`0x5600 | slot`) derived from `src/core/screen/vdisplay_mode_policy.h`.
- **Lock-Free Shared-Memory IPC:** Reuses `src/core/screen/vdisplay_wire.h`
  verbatim (`VDisplayControlBlock`, 8-slot `VDisplayAuRing`, `VDisplayCursorSection`)
  mapped from unnamed section handles duplicated by `satellite-vdisplay-broker.exe`.
- **Zero-Copy Bypass & 3-Slot Pool:** Passes compatible swap-chain textures
  directly into in-driver encode with a strict 100 ms hold ceiling, falling back
  to a 3-slot NV12/P010 GPU pool (retaining the newest frame for `Again`/`Keyframe`)
  or capture-only mode (DXGI Desktop Duplication in `satellite.exe`).
- **Hardware Cursor Channel:** Uses `IddCxMonitorSetupHardwareCursor2` and
  `IddCxMonitorQueryHardwareCursor3` (`256x256` alpha + XOR).
- **Layer-3 Watchdog:** `EvtFileCleanup` / `EvtFileClose` on the broker's device
  handle (plus a 5-second host heartbeat watchdog) immediately departs the
  virtual display so physical monitors return automatically on any crash.

## Building & Signing
Built cleanly via `.github/workflows/windows-driver-ci.yml` using the NuGet WDK
(`Microsoft.Windows.WDK.x64`) so normal PR CI builds require zero WDK setup.
Release distribution submits the driver CAB to Microsoft Partner Center for
Attestation Signing (never self-signed root CAs).
