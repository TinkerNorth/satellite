// SPDX-License-Identifier: LGPL-3.0-or-later

// Cold-path Windows display, shader, and hardware/software video encoder probing.
// Provides real per-adapter EncodeAdapterCapacity discovery for EncodeBudgetManager
// and vendor-ordered encoder instantiation for WinEncodePipeline & WinPictureSupportAdapter.
#pragma once

#ifdef _WIN32

#include "core/screen/display_strategy_policy.h"
#include "core/screen/encode_budget.h"
#include "core/screen/picture_port.h"
#include "core/screen/win_picture_policy.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace satellite::screen::win {

class WinVirtualDisplayPool;
class WindowsDisplayTopologyPort;

struct WinSystemProbeOutcome {
    WinDisplaySnapshot display;
    WinEncoderChoice choice;
    std::vector<WinEncoderProbeResult> probes;
    VirtualDisplayDriverInfo vddInfo;
    std::vector<DisplayDescriptor> displays;
    uint32_t windowsBuild = 0U;
};

uint32_t detectWindowsBuildNumber() noexcept;
bool choiceSupportsHdr10(const WinEncoderChoice& choice) noexcept;
bool probeSupportsCodec(const WinEncoderProbeResult& p, VideoCodec codec,
                        bool requireHdr10) noexcept;
uint32_t findAdapterDeviceId(const WinDisplaySnapshot& display, uint32_t luidLow,
                             int32_t luidHigh) noexcept;

bool probeAdapterBackends(const WinAdapterInfo& adapter,
                          std::vector<WinEncoderProbeResult>& probes);

std::unique_ptr<IWinVideoEncoder> createWinVideoEncoder(WinEncoderBackend backend);

WinSystemProbeOutcome probeWindowsSystem(WinVirtualDisplayPool* vdisplay,
                                         WindowsDisplayTopologyPort* topology,
                                         std::atomic<bool>& shadersVerified,
                                         std::string_view targetDisplayId = {});

PictureSupport buildWindowsPictureSupport(const WinSystemProbeOutcome& probe,
                                          const WindowsDisplayTopologyPort* topology);

// Probes non-software GPUs and reports actual hardware encode readiness + session budgets.
std::vector<EncodeAdapterCapacity> probeWindowsEncodeAdapters();

// Resolves a logical adapterIndex (matching probeWindowsEncodeAdapters() ordering) back to
// its DXGI WinAdapterInfo for cross-adapter offload in WinEncodePipeline.
bool resolveWindowsAdapterByIndex(uint32_t adapterIndex, WinAdapterInfo& outAdapter);

} // namespace satellite::screen::win

#endif
