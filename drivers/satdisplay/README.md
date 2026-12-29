# SatelliteDisplay (UMDF2 IddCx 1.10 Indirect Display Driver)

Self-contained Protocol 1.2 indirect display driver for Satellite:

- **Lease-backed multi-display pool:** Up to 8 concurrent virtual displays (`MAX_DISPLAYS = 8`) with persistent per-connector reservations and unbiased-interrupt lease reaping so a crashed host never orphans a monitor.
- **Zero-copy shared GPU frame ring:** 4-slot NT-handle `DXGIKeyedMutex` + read-only `FramePage` section + event push from the driver's swapchain worker directly into Satellite's GPU capture pipeline without running a privileged broker service.
- **HDR10 & Wide Color Gamut (IddCx 1.10):** Advertises `IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16`, `IDDCX_TARGET_CAPS_HIGH_COLOR_SPACE`, CTA-861 HDR Static Metadata + BT.2020 EDID, and per-frame `IDDCX_METADATA2` color space / luminance metadata.
- **Universal DIRID-13 packaging:** Installed via `SatelliteDisplay.inf` (`UmdfLibraryVersion=2.33.0`, `PnpLockdown=1`, `UmdfImpersonationLevel=Impersonation`) and verified with `InfVerif /v /u`.

Ported from TinkerNorth `satellite-display` (MIT). See `THIRD_PARTY.md`.
