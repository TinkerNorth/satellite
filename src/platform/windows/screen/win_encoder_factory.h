// SPDX-License-Identifier: LGPL-3.0-or-later

// Narrow internal encoder factory testability seam for WinEncodePipeline.
// Allows deterministic < 5 ms GPU-less unit tests verifying vendor ordering,
// HDR10->SDR HdrMode::Auto downgrade, SW pic.hdr10 == false, Repair LTR guard,
// and in-place reconfigure + RES-7 rollback.
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/win_display_probe.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <cstdint>
#include <memory>
#include <string_view>

namespace satellite::screen::win {

class IWinEncoderFactory {
  public:
    virtual ~IWinEncoderFactory() = default;

    virtual WinSystemProbeOutcome probeForAdapter(uint32_t luidLow, int32_t luidHigh,
                                                  std::string_view displayId) = 0;
    virtual bool resolveAdapterByIndex(uint32_t adapterIndex, WinAdapterInfo& outAdapter) = 0;
    virtual std::unique_ptr<IWinVideoEncoder> createEncoder(WinEncoderBackend backend) = 0;
};

class RealWinEncoderFactory final : public IWinEncoderFactory {
  public:
    WinSystemProbeOutcome probeForAdapter(uint32_t luidLow, int32_t luidHigh,
                                          std::string_view displayId) override {
        WinSystemProbeOutcome out =
            probeWindowsSystem(nullptr, nullptr, shadersVerified_, displayId);
        // Ensure target adapter probes exist when encoding on a non-owner GPU.
        if (luidLow != 0U || luidHigh != 0) {
            bool foundTarget = false;
            for (const auto& p : out.probes) {
                if (p.adapterLuidLow == luidLow && p.adapterLuidHigh == luidHigh) {
                    foundTarget = true;
                    break;
                }
            }
            if (!foundTarget) {
                for (const auto& ad : out.display.allAdapters) {
                    if (ad.luidLow == luidLow && ad.luidHigh == luidHigh) {
                        probeAdapterBackends(ad, out.probes);
                        break;
                    }
                }
            }
        }
        return out;
    }

    bool resolveAdapterByIndex(uint32_t adapterIndex, WinAdapterInfo& outAdapter) override {
        return resolveWindowsAdapterByIndex(adapterIndex, outAdapter);
    }

    std::unique_ptr<IWinVideoEncoder> createEncoder(WinEncoderBackend backend) override {
        return createWinVideoEncoder(backend);
    }

  private:
    std::atomic<bool> shadersVerified_{false};
};

} // namespace satellite::screen::win

#endif
