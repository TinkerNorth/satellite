// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core hardware encoder session budget & 5-step degradation ladder,
// plus dynamic shared-bitstream subscriber split rule.
// Owned at runtime inside `RoleOwned<EncodeBudgetManager, ThreadRole::ScreenWorker>`
// (zero mutexes, zero OS/GPU headers).
#pragma once

#include "core/screen/stream_registry.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

inline constexpr uint32_t MAX_SOFTWARE_ENCODE_SESSIONS = 2U;
inline constexpr uint32_t SW_FALLBACK_MAX_WIDTH = 1280U;
inline constexpr uint32_t SW_FALLBACK_MAX_HEIGHT = 720U;
inline constexpr uint32_t SW_FALLBACK_MAX_FPS = 30U;
inline constexpr uint64_t SW_FALLBACK_MAX_BPS = 6'000'000ULL;
inline constexpr double SHARED_SPLIT_RATIO = 0.65;
inline constexpr uint64_t SHARED_SPLIT_SUSTAIN_US = 3'000'000ULL;
inline constexpr uint32_t SHARED_SPLIT_PLI_THRESHOLD = 3U;

enum class EncodeAllocationLevel : uint8_t {
    Level0ExactReuse = 0,
    Level1PrimaryHw = 1,
    Level2SecondaryGpuOffload = 2,
    Level3ClosestActiveSnap = 3,
    Level4BoundedSoftware = 4,
    Exhausted = 5,
};

struct ActivePipelineSummary {
    uint32_t pipelineId = 0;
    EncodeProfileKey key{};
    uint32_t adapterIndex = 0;
    bool softwareEncoder = false;
    uint32_t subscriberCount = 0;
};

struct EncodeAdapterCapacity {
    uint32_t adapterIndex = 0;
    bool primary = false;
    bool hardwareEncodeAvailable = true;
    uint32_t maxConcurrentSessions = 8U;
    uint32_t activeSessions = 0U;
    double estimatedLoad = 0.0; // 0.0 .. 1.0
};

struct EncodeAllocationDecision {
    EncodeAllocationLevel level = EncodeAllocationLevel::Exhausted;
    bool reuseExistingPipeline = false;
    uint32_t existingPipelineId = 0U;
    uint32_t chosenAdapterIndex = 0U;
    bool softwareEncoder = false;
    EncodeProfileKey effectiveKey{};
    std::string degradationReason;
};

struct SharedSplitMetrics {
    uint64_t leaderTargetBps = 0;
    uint64_t subscriberTargetBps = 0;
    uint64_t belowRatioSinceUs = 0;
    uint32_t subscriberPliCount10s = 0;
    bool siblingHasZeroLoss = true;
    uint64_t nowUs = 0;
};

class EncodeBudgetManager {
  public:
    // Evaluates the 5-step hardware encoder session degradation ladder without
    // ever degrading or evicting an existing live pipeline.
    static EncodeAllocationDecision
    decideAllocation(const EncodeProfileKey& requested, const ViewerDescriptor& viewer,
                     const std::vector<ActivePipelineSummary>& activePipelines,
                     const std::vector<EncodeAdapterCapacity>& adapters,
                     bool primaryHwOpenFailed = false) noexcept;

    // Returns true when a shared-bitstream subscriber diverges enough from the
    // leader (> 1.5x lower bitrate for > 3 s, or > 3 PLIs/10s while siblings are clean)
    // that it should be promoted onto its own EncodePipeline.
    static bool shouldSplitSharedSubscriber(const SharedSplitMetrics& metrics) noexcept;
};

} // namespace satellite::screen
