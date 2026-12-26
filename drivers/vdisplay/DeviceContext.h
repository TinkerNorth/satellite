// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal driver context types and cross-module interfaces for SatelliteVDisplay
// (UMDF2 IddCx 1.9 / 1.10 indirect display driver with zero-copy in-driver encode,
// 3-slot GPU pool, hardware cursor channel, and Layer-3 handle-close watchdog).
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <wdf.h>
#include <iddcx.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>

#include "SatelliteVDisplayIoctl.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/screen/vdisplay_wire.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace satellite::vdisplay {

class SharedMemoryBridge;
class InDriverEncoder;
class SwapChainProcessor;
class HardwareCursorChannel;

struct DeviceContext {
    WDFDEVICE wdfDevice = nullptr;
    IDDCX_ADAPTER adapter = nullptr;
    IDDCX_MONITOR monitor = nullptr;

    uint32_t iddcxMajor = 1U;
    uint32_t iddcxMinor = 9U;
    uint32_t osBuildNumber = 0U;
    uint32_t capabilitiesMask = 0U;
    LUID renderAdapterLuid{};

    VDisplayMonitorSpecRequest activeSpec{};
    std::atomic<bool> monitorConnected{false};
    std::atomic<bool> inDriverEncodeEnabled{true};
    std::atomic<bool> realtimeGpuPrioEnabled{true};
    std::atomic<bool> brokerHandleOpen{false};

    std::mutex lifecycleMtx;
    std::unique_ptr<SharedMemoryBridge> bridge;
    std::unique_ptr<SwapChainProcessor> swapChain;
    std::unique_ptr<HardwareCursorChannel> cursor;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, getDeviceContext)

struct MonitorContext {
    DeviceContext* deviceCtx = nullptr;
    uint32_t connectorIndex = 0U;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MonitorContext, getMonitorContext)

// Adapter.cpp
NTSTATUS registerIddCxAdapter(DeviceContext* ctx) noexcept;
NTSTATUS setAdapterRenderLuid(DeviceContext* ctx, LUID luid) noexcept;
NTSTATUS EVT_IDD_CX_ADAPTER_INIT_FINISHED(_In_ IDDCX_ADAPTER adapterObject,
                                          _In_ const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs);
NTSTATUS EVT_IDD_CX_ADAPTER_COMMIT_MODES2(_In_ IDDCX_ADAPTER adapterObject,
                                          _In_ const IDARG_IN_COMMITMODES2* pInArgs);
NTSTATUS EVT_IDD_CX_ADAPTER_COMMIT_MODES(_In_ IDDCX_ADAPTER adapterObject,
                                         _In_ const IDARG_IN_COMMITMODES* pInArgs);

// Monitor.cpp
std::array<uint8_t, 256> buildSyntheticEdid(const VDisplayMonitorSpecRequest& spec) noexcept;
NTSTATUS createVirtualMonitor(DeviceContext* ctx, const VDisplayMonitorSpecRequest& spec) noexcept;
NTSTATUS updateVirtualMonitorMode(DeviceContext* ctx,
                                  const VDisplayMonitorSpecRequest& spec) noexcept;
void departVirtualMonitor(DeviceContext* ctx) noexcept;

NTSTATUS
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2(_In_ const IDARG_IN_PARSEMONITORDESCRIPTION2* pInArgs,
                                      _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs);
NTSTATUS EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES(
    _In_ IDDCX_MONITOR monitorObject, _In_ const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    _Out_ IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs);
NTSTATUS EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES2(_In_ IDDCX_MONITOR monitorObject,
                                                _In_ const IDARG_IN_QUERYTARGETMODES2* pInArgs,
                                                _Out_ IDARG_OUT_QUERYTARGETMODES* pOutArgs);
NTSTATUS EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN(_In_ IDDCX_MONITOR monitorObject,
                                             _In_ const IDARG_IN_SETSWAPCHAIN* pInArgs);
NTSTATUS EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN(_In_ IDDCX_MONITOR monitorObject);

// Driver.cpp helpers
uint32_t queryWindowsBuildNumber() noexcept;
void onBrokerHandleClosed(DeviceContext* ctx) noexcept;

} // namespace satellite::vdisplay
