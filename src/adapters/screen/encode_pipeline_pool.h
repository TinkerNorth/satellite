// SPDX-License-Identifier: LGPL-3.0-or-later

// Multi-stream zero-copy encode pipeline pool & shared bitstream fan-out.
// Control plane runs exclusively inside RoleOwned<..., ThreadRole::ScreenWorker>
// (zero TrackedMutexes!). Hot encode threads interact only via lock-free
// atomics + PassCount retirement (zero locks, zero heap allocations).
#pragma once

#include "core/role_owned.h"
#include "core/screen/display_capture_hub.h"
#include "core/screen/encode_budget.h"
#include "core/screen/pass_count.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_types.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace satellite::screen {

// Lock-free bitstream fan-out sink attached to one IEncodePipeline.
// Fans out a single encoded Annex-B frame to up to MAX_ACTIVE_STREAMS compatible
// IPictureSink subscribers (PictureLinks or external GameStream sinks) with zero
// extra GPU encodes, zero locks, and zero allocations on ThreadRole::ScreenPicture.
class FanoutPictureSink final : public IPictureSink {
  public:
    FanoutPictureSink() = default;
    ~FanoutPictureSink() override = default;
    FanoutPictureSink(const FanoutPictureSink&) = delete;
    FanoutPictureSink& operator=(const FanoutPictureSink&) = delete;

    // Control plane (ThreadRole::ScreenWorker only): attach / detach subscribers
    // safely using PassCount retirement so the encode thread never dereferences
    // a detached sink.
    bool addSubscriber(uint32_t streamId, IPictureSink* sink) noexcept;
    void removeSubscriber(uint32_t streamId) noexcept;
    size_t subscriberCount() const noexcept;
    bool empty() const noexcept { return subscriberCount() == 0U; }

    // IPictureSink (hot path: ThreadRole::ScreenPicture, zero locks / zero allocs):
    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override;
    void onPicture(const EncodedPicture& picture) noexcept override;
    void onCannot() noexcept override;
    void onLeftOut() noexcept override;
    void onBlocked(bool blocked) noexcept override;
    void onFailed(PictureStage stage, int64_t code) noexcept override;

  private:
    struct Slot {
        std::atomic<uint32_t> streamId{0};
        std::atomic<IPictureSink*> sink{nullptr};
        std::atomic<bool> needsInitialKeyframe{false};
    };

    void waitForHotPass() const noexcept;
    IPictureSink* findAttachedSink(uint32_t streamId) const noexcept;
    void clearInitialKeyframeFlag(uint32_t streamId) noexcept;

    std::array<Slot, MAX_ACTIVE_STREAMS> slots_{};
    PassCount hotPass_{};
    // Tracks which subscriber stream IDs accepted an order for the current in-flight frame
    // (re-verified against slots_ under hotPass_ so detached sinks are never dereferenced).
    std::array<uint32_t, MAX_ACTIVE_STREAMS> pendingStreamIds_{};
    std::array<uint32_t, MAX_ACTIVE_STREAMS> pendingFrames_{};
    std::array<uint32_t, MAX_ACTIVE_STREAMS> pendingRefFrames_{};
    std::array<bool, MAX_ACTIVE_STREAMS> pendingWantedKeyframe_{};
    size_t pendingCount_ = 0U;
    std::chrono::steady_clock::time_point lastKeyframeAt_{};
};

// Factory hooks allowing OS layers (Windows/Linux/macOS) or pure unit-test
struct AttachedPipelineInfo {
    uint32_t pipelineId = 0U;
    EncodeAllocationLevel level = EncodeAllocationLevel::Exhausted;
    bool reusedExisting = false;
    bool softwareEncoder = false;
    EncodeProfileKey effectiveKey{};
    std::string degradationReason;
};

// Lock-free wake fan-out for IPicturePort::orderChanged() invoked on the hot
// ScreenSend thread. Lives outside RoleOwned<EncodePipelinePool, ScreenWorker>
// so ScreenSend never triggers foreignRoleUses and never dereferences a stopped
// IEncodePipeline (quiescent reclamation via PassCount + memory_order_seq_cst).
class PipelineOrderWakeHub {
  public:
    void registerPipeline(IEncodePipeline* pipeline) noexcept;
    void unregisterPipeline(IEncodePipeline* pipeline) noexcept;
    void notifyAll() noexcept;

  private:
    std::array<std::atomic<IEncodePipeline*>, MAX_ACTIVE_STREAMS> slots_{};
    PassCount pass_{};
};

// Single-threaded control-plane pool (owned via RoleOwned<..., ScreenWorker>).
// Manages 1 IDisplayCaptureHub per active DisplaySource and N shared
// IEncodePipeline + FanoutPictureSink instances across up to 16 streams.
class EncodePipelinePool {
  public:
    explicit EncodePipelinePool(EncodePoolFactories factories = {},
                                PipelineOrderWakeHub* orderWakeHub = nullptr);
    ~EncodePipelinePool();
    EncodePipelinePool(const EncodePipelinePool&) = delete;
    EncodePipelinePool& operator=(const EncodePipelinePool&) = delete;

    void setFactories(EncodePoolFactories factories) noexcept { factories_ = std::move(factories); }
    void setCursorSink(ICursorSink* sink) noexcept;

    // Ensures a capture hub is running for `hubSpec` and attaches `streamId` +
    // `subscriberSink` to an existing or newly allocated IEncodePipeline per the
    // 5-step EncodeBudgetManager degradation ladder.
    AttachedPipelineInfo attachStream(uint32_t streamId, const DisplayCaptureHubStart& hubSpec,
                                      const EncodeProfileKey& requestedKey,
                                      const ViewerDescriptor& viewer, const VideoParams& video,
                                      uint64_t initialBps, uint32_t maxFrameBytes, HdrMode hdrMode,
                                      IPictureSink& subscriberSink, std::string& errorDetail);

    // Detaches `streamId`; stops and tears down any pipeline or capture hub whose
    // subscriber count reaches 0.
    void detachStream(uint32_t streamId);

    // Attempts in-place reconfigure (resolution/fps/codec/HDR10) on a single-subscriber
    // pipeline without tearing down its capture hub or D3D11 device (RES-7 rollback on failure).
    PipelineReconfigureResult reconfigureStream(uint32_t streamId, const EncodeProfileKey& nextKey,
                                                const VideoParams& nextVideo, uint64_t nextBps,
                                                uint32_t maxFrameBytes, HdrMode nextHdrMode,
                                                std::string& errorDetail);

    // Lock-free query of delivered virtual frames on the capture hub for `sourceId`.
    uint64_t virtualFramesDeliveredForSource(const std::string& sourceId) const noexcept;

    // Updates bitrate on the pipeline serving `streamId` (takes max target across
    // shared subscribers so a slower viewer never pulls down a fast leader).
    void updateStreamBitrate(uint32_t streamId, uint64_t targetBps);

    // Requests an immediate keyframe on the pipeline serving `streamId`.
    void requestKeyframe(uint32_t streamId) noexcept;

    // Re-evaluates dynamic shared-bitstream split rule: if `streamId` is sharing a
    // pipeline and its metrics warrant promotion, returns true so caller can rebind.
    bool shouldSplitStream(uint32_t streamId, const SharedSplitMetrics& metrics) const noexcept;

    std::vector<ActivePipelineSummary> activePipelineSummaries() const;
    size_t activeHubCount() const noexcept { return hubs_.size(); }
    size_t activePipelineCount() const noexcept { return pipelines_.size(); }

    void shutdownAll() noexcept;

  private:
    struct HubEntry {
        std::string sourceId;
        std::unique_ptr<IDisplayCaptureHub> hub;
        uint32_t refCount = 0U;
    };

    struct PipelineEntry {
        uint32_t pipelineId = 0U;
        std::string sourceId;
        EncodeProfileKey key{};
        uint32_t adapterIndex = 0U;
        bool softwareEncoder = false;
        std::unique_ptr<FanoutPictureSink> fanout;
        std::unique_ptr<IEncodePipeline> pipeline;
        std::unordered_map<uint32_t, uint64_t> subscriberBps;
    };

    struct StreamBinding {
        uint32_t pipelineId = 0U;
        std::string sourceId;
    };

    EncodePoolFactories factories_;
    PipelineOrderWakeHub* orderWakeHub_ = nullptr;
    ICursorSink* cursorSink_ = nullptr;
    uint32_t nextPipelineId_ = 1U;
    std::unordered_map<std::string, HubEntry> hubs_;
    std::unordered_map<uint32_t, PipelineEntry> pipelines_;
    std::unordered_map<uint32_t, StreamBinding> bindings_;
};

// Enforces ScreenWorker single-thread ownership with zero mutexes.
using ScreenWorkerEncodePool = RoleOwned<EncodePipelinePool, ThreadRole::ScreenWorker>;

} // namespace satellite::screen
