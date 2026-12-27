// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared IOCTL ABI between the Windows SatelliteVDisplay UMDF2 IddCx driver
// (drivers/vdisplay/) and the LocalSystem SatelliteVDisplayBroker service
// (helper/vdisplay-broker/). Contains pure POD structs and CTL_CODE constants.
#pragma once

#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace satellite::vdisplay {

// Device interface GUID published by SatelliteVDisplay.dll so the LocalSystem
// broker can locate and open the software device reliably.
// {9E4E3D7A-4C6B-4E91-9A25-3B8C4F1E2D70}
#ifdef _WIN32
inline constexpr GUID GUID_DEVINTERFACE_SATELLITE_VDISPLAY = {
    0x9e4e3d7aU, 0x4c6bU, 0x4e91U, {0x9aU, 0x25U, 0x3bU, 0x8cU, 0x4fU, 0x1eU, 0x2dU, 0x70U}};

inline constexpr uint32_t FILE_DEVICE_SATELLITE_VDISPLAY = 0x8000U;

inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_ATTACH_IPC =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x801U, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_CREATE_MONITOR =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x802U, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_UPDATE_MODE =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x803U, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_DESTROY_MONITOR =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x804U, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_GET_STATUS =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x805U, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD IOCTL_SATELLITE_VDISPLAY_RESET_PIPELINE =
    CTL_CODE(FILE_DEVICE_SATELLITE_VDISPLAY, 0x806U, METHOD_BUFFERED, FILE_ANY_ACCESS);
#endif

inline constexpr uint32_t SATELLITE_VDISPLAY_IOCTL_VERSION = 1U;
inline constexpr uint32_t SATELLITE_VDISPLAY_DRIVER_VERSION[4] = {1U, 0U, 0U, 100U};

// Passed by broker after duplicating unnamed section/event handles into WUDFHost.
// Handle values are stored as uint64_t for clean 64-bit ABI alignment.
struct VDisplayAttachIpcRequest {
    uint32_t structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    uint32_t flags = 0U; // bit0: enableInDriverEncode, bit1: enableRealtimeGpuPriority
    uint64_t controlSectionHandle = 0ULL;
    uint64_t auRingSectionHandle = 0ULL;
    uint64_t cursorSectionHandle = 0ULL;
    uint64_t orderEventHandle = 0ULL;
    uint64_t auReadyEventHandle = 0ULL;
    uint64_t cursorEventHandle = 0ULL;
    uint32_t auRingBytes = 0U;
    uint32_t reserved = 0U;
};

inline constexpr uint32_t VDISPLAY_ATTACH_FLAG_IN_DRIVER_ENCODE = 1U << 0U;
inline constexpr uint32_t VDISPLAY_ATTACH_FLAG_REALTIME_GPU_PRIO = 1U << 1U;

struct VDisplayMonitorSpecRequest {
    uint32_t structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    uint32_t width = 1920U;
    uint32_t height = 1080U;
    uint32_t refreshHz = 120U;
    uint32_t renderAdapterLuidLow = 0U;
    int32_t renderAdapterLuidHigh = 0;
    uint32_t clientSerial = 0x53415401U;
    uint16_t clientProductId = 0x5601U;
    uint8_t clientIdentitySlot = 1U;
    uint8_t hdr10 = 0U;
    uint8_t inDriverEncode = 1U;
    uint8_t cursorSeparate = 0U;
    uint8_t reserved[2] = {};
};

struct VDisplayDriverStatusReply {
    uint32_t structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    uint32_t driverVersion[4] = {};
    uint32_t iddcxMajor = 0U;
    uint32_t iddcxMinor = 0U;
    uint32_t capabilitiesMask = 0U;
    uint32_t adapterLuidLow = 0U;
    int32_t adapterLuidHigh = 0;
    uint32_t activeWidth = 0U;
    uint32_t activeHeight = 0U;
    uint32_t activeRefreshHz = 0U;
    uint8_t monitorActive = 0U;
    uint8_t swapChainActive = 0U;
    uint8_t hdr10Active = 0U;
    uint8_t inDriverEncodeActive = 0U;
};

enum class VDisplayResetKind : uint32_t {
    ResetEncoderInPlace = 1U,
    RecycleSwapChainPool = 2U,
    DisableZeroCopyBypass = 3U,
    SwitchToCaptureOnly = 4U,
};

struct VDisplayResetRequest {
    uint32_t structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    uint32_t resetKind = static_cast<uint32_t>(VDisplayResetKind::ResetEncoderInPlace);
};

} // namespace satellite::vdisplay
