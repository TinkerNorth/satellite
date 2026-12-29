// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core external media attachment port (implemented by ScreenService,
// consumed by GameStreamSatelliteAdapter so src/gamestream/ never includes
// src/app/screen_service.h).
#pragma once

#include "core/screen/apps_port.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_api.h"
#include "core/screen/stream_params.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::screen {

// External media attachment (used by the opt-in GameStream host adapter) to drive
// Satellite's capture/encode, virtual display, and 5 ms audio pipeline with zero
// locks and zero heap allocations on the media hot path.
struct ExternalMediaRequest {
    std::string appId; // empty or DESKTOP_APP_ID -> Desktop
    VideoParams video{};
    uint64_t initialBitrateBps = 20'000'000;
    uint64_t minBitrateBps = 5'000'000;
    uint64_t maxBitrateBps = 20'000'000;
    DisplayStrategy displayStrategy = DisplayStrategy::Auto;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X1;
    HdrMode hdrMode = HdrMode::Auto;
    bool matchClientMode = true;
    uint8_t audioChannels = 2; // 0 = no audio, 2 / 6 / 8
    uint8_t clientIdentitySlot = 1U;
    bool launchApp = true;
};

class IExternalMediaSink {
  public:
    virtual ~IExternalMediaSink() = default;
    // Hot-path callbacks from capture/encode & sound threads: zero locks, zero allocs.
    virtual void onExternalVideoFrame(const EncodedPicture& picture) noexcept = 0;
    virtual void onExternalAudioPcm5ms(const float* interleavedPcm,
                                       size_t totalSamples) noexcept = 0;
};

class IExternalMediaHost {
  public:
    virtual ~IExternalMediaHost() = default;

    virtual ScreenOverview overview() = 0;
    virtual LibraryDocument library() = 0;
    virtual std::optional<AppArtFile> appArt(const std::string& appId,
                                             std::string_view variant) = 0;
    virtual void launchExternalApp(const std::string& appId) = 0;
    virtual bool startExternalMedia(const ExternalMediaRequest& req, IExternalMediaSink* sink) = 0;
    virtual bool updateExternalMedia(const ExternalMediaRequest& req) = 0;
    virtual void stopExternalMedia() = 0;
    virtual void setExternalStopCallback(std::function<void()> cb) = 0;
    virtual void requestExternalKeyframe() noexcept = 0;
    virtual void requestExternalRepair(uint32_t refFrame) noexcept = 0;
    virtual void setExternalTargetBitrateBps(uint64_t bps) noexcept = 0;
};

} // namespace satellite::screen
