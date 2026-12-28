// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/encode_budget.h"

#include <algorithm>

namespace satellite::screen {

namespace {

bool viewerSupportsProfile(const ViewerDescriptor& viewer, const EncodeProfileKey& key) noexcept {
    if (viewer.videoCount == 0U) return true;
    for (uint8_t i = 0U; i < viewer.videoCount && i < ViewerDescriptor::MAX_VIDEO; ++i) {
        const ViewerVideo& cap = viewer.video[i];
        if (cap.codec != key.codec) continue;
        if (cap.maxWidth > 0U && key.width > cap.maxWidth) continue;
        if (cap.maxHeight > 0U && key.height > cap.maxHeight) continue;
        if (cap.maxFps > 0U && key.fps > cap.maxFps) continue;
        if (key.hdr10 && !cap.hdr10) continue;
        if (key.chroma == ChromaSubsampling::Yuv444 && !cap.chroma444) continue;
        return true;
    }
    return false;
}

} // namespace

EncodeAllocationDecision EncodeBudgetManager::decideAllocation(
    const EncodeProfileKey& requested, const ViewerDescriptor& viewer,
    const std::vector<ActivePipelineSummary>& activePipelines,
    const std::vector<EncodeAdapterCapacity>& adapters, bool primaryHwOpenFailed) noexcept {
    EncodeAllocationDecision dec;
    dec.effectiveKey = requested;

    // Level 0: Exact EncodeProfileKey match on the same DisplaySource -> 0 new HW sessions!
    for (const ActivePipelineSummary& pipe : activePipelines) {
        if (pipe.key == requested) {
            dec.level = EncodeAllocationLevel::Level0ExactReuse;
            dec.reuseExistingPipeline = true;
            dec.existingPipelineId = pipe.pipelineId;
            dec.chosenAdapterIndex = pipe.adapterIndex;
            dec.softwareEncoder = pipe.softwareEncoder;
            dec.effectiveKey = pipe.key;
            return dec;
        }
    }

    // Level 1: Dedicated HW session on primary dGPU when load < 0.80 and slots remain.
    if (!primaryHwOpenFailed) {
        for (const EncodeAdapterCapacity& ad : adapters) {
            if (!ad.primary || !ad.hardwareEncodeAvailable) continue;
            if (ad.activeSessions < ad.maxConcurrentSessions && ad.estimatedLoad < 0.80) {
                dec.level = EncodeAllocationLevel::Level1PrimaryHw;
                dec.chosenAdapterIndex = ad.adapterIndex;
                dec.softwareEncoder = false;
                return dec;
            }
        }
    }

    // Level 2: Secondary GPU offload (e.g. Intel iGPU oneVPL or AMD iGPU AMF).
    for (const EncodeAdapterCapacity& ad : adapters) {
        if (ad.primary || !ad.hardwareEncodeAvailable) continue;
        if (ad.activeSessions < ad.maxConcurrentSessions && ad.estimatedLoad < 0.90) {
            dec.level = EncodeAllocationLevel::Level2SecondaryGpuOffload;
            dec.chosenAdapterIndex = ad.adapterIndex;
            dec.softwareEncoder = false;
            dec.degradationReason = "encoder_offloaded_secondary_gpu";
            return dec;
        }
    }

    // Level 3: Snap to closest compatible active profile on the same DisplaySource.
    const ActivePipelineSummary* bestSnap = nullptr;
    uint64_t bestScore = 0U;
    for (const ActivePipelineSummary& pipe : activePipelines) {
        if (pipe.key.displaySourceKey != requested.displaySourceKey) continue;
        if (!viewerSupportsProfile(viewer, pipe.key)) continue;
        const uint64_t score = static_cast<uint64_t>(pipe.key.width) *
                               static_cast<uint64_t>(pipe.key.height) *
                               static_cast<uint64_t>(pipe.key.fps);
        if (bestSnap == nullptr || score > bestScore) {
            bestSnap = &pipe;
            bestScore = score;
        }
    }
    if (bestSnap != nullptr) {
        dec.level = EncodeAllocationLevel::Level3ClosestActiveSnap;
        dec.reuseExistingPipeline = true;
        dec.existingPipelineId = bestSnap->pipelineId;
        dec.chosenAdapterIndex = bestSnap->adapterIndex;
        dec.softwareEncoder = bestSnap->softwareEncoder;
        dec.effectiveKey = bestSnap->key;
        dec.degradationReason = "encoder_slots_shared";
        return dec;
    }

    // Level 4: Bounded software fallback (max 1280x720 @ 30 fps, max 6 Mbps, max 2 sessions).
    uint32_t swActive = 0U;
    for (const ActivePipelineSummary& pipe : activePipelines) {
        if (pipe.softwareEncoder) ++swActive;
    }
    if (swActive < MAX_SOFTWARE_ENCODE_SESSIONS) {
        dec.level = EncodeAllocationLevel::Level4BoundedSoftware;
        dec.softwareEncoder = true;
        dec.effectiveKey.codec = VideoCodec::H264;
        dec.effectiveKey.width = std::min<uint32_t>(requested.width > 0U ? requested.width : 1280U,
                                                    SW_FALLBACK_MAX_WIDTH);
        dec.effectiveKey.height = std::min<uint32_t>(
            requested.height > 0U ? requested.height : 720U, SW_FALLBACK_MAX_HEIGHT);
        dec.effectiveKey.fps =
            std::min<uint32_t>(requested.fps > 0U ? requested.fps : 30U, SW_FALLBACK_MAX_FPS);
        dec.effectiveKey.hdr10 = false;
        dec.effectiveKey.chroma = ChromaSubsampling::Yuv420;
        dec.effectiveKey.bitrateBucketMbps = std::min<uint32_t>(requested.bitrateBucketMbps, 6U);
        dec.degradationReason = "encoder_slots_sw_fallback";
        return dec;
    }

    // Exhausted: HTTP 503 ENCODER_CAPACITY_EXHAUSTED (never degrade or evict live streams).
    dec.level = EncodeAllocationLevel::Exhausted;
    dec.degradationReason = "encoder_capacity_exhausted";
    return dec;
}

bool EncodeBudgetManager::shouldSplitSharedSubscriber(const SharedSplitMetrics& metrics) noexcept {
    if (metrics.subscriberPliCount10s > SHARED_SPLIT_PLI_THRESHOLD && metrics.siblingHasZeroLoss) {
        return true;
    }
    if (metrics.leaderTargetBps > 0U && metrics.subscriberTargetBps > 0U &&
        static_cast<double>(metrics.subscriberTargetBps) <
            static_cast<double>(metrics.leaderTargetBps) * SHARED_SPLIT_RATIO) {
        if (metrics.belowRatioSinceUs > 0U && metrics.nowUs >= metrics.belowRatioSinceUs &&
            (metrics.nowUs - metrics.belowRatioSinceUs) >= SHARED_SPLIT_SUSTAIN_US) {
            return true;
        }
    }
    return false;
}

} // namespace satellite::screen
