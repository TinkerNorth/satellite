// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free, zero-allocation consumer of SatelliteVDisplay's in-driver encode
// VDisplayAuRing and hardware cursor VDisplayCursorSection, driven by Wave A1's
// 6-level VDisplayRecoveryLadder. Runs on ThreadRole::ScreenPicture and returns
// cleanly on Level-4 downgrade (virtual_capture) or Level-6 fallback
// (physical_mirror) so WindowsPicturePort transitions seamlessly.
#pragma once

#ifdef _WIN32

#include "core/screen/picture_port.h"
#include "core/screen/vdisplay_recovery.h"
#include "core/screen/vdisplay_wire.h"
#include "platform/windows/screen/vdisplay_broker_client.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace satellite::screen::win {

enum class VDisplayLoopOutcome : uint8_t {
    Stopped = 0,
    DowngradeToVirtualCapture = 1,
    FallbackToPhysicalMirror = 2,
    Failed = 3,
};

struct VDisplayCursorUpdate {
    VDisplayCursorSnapshot meta{};
    std::span<const uint8_t> shapeBytes;
};

class VDisplayPictureAdapter {
  public:
    using OnFrameDeliveredFn = std::function<void(uint64_t totalFrames)>;
    using OnCursorUpdateFn = std::function<void(const VDisplayCursorUpdate& update)>;
    using OnBrokerResetFn = std::function<void(uint32_t resetKind)>;
    using OnBrokerRecommitFn = std::function<void()>;

    // Optional lock-free control offload callbacks so ScreenPicture never
    // acquires broker locks or performs named-pipe IPC on the hot loop.
    struct ControlDispatch {
        OnBrokerResetFn resetPipeline;
        OnBrokerRecommitFn recommitMode;
    };

    VDisplayPictureAdapter() noexcept = default;
    ~VDisplayPictureAdapter() = default;
    VDisplayPictureAdapter(const VDisplayPictureAdapter&) = delete;
    VDisplayPictureAdapter& operator=(const VDisplayPictureAdapter&) = delete;

    // Pre-allocates the fixed AU scratch buffer and cursor shape buffer once
    // before entering the hot loop so zero heap allocations occur per frame.
    bool prepare(const MappedVDisplayIpc& ipc, const PictureStart& startSpec,
                 size_t maxAuBytes = STREAM_MAX_FRAME_BYTES);

    // Runs the lock-free hot drain loop on the caller's ScreenPicture thread
    // until stopRequested becomes true, a recovery transition occurs, or a
    // fatal failure happens.
    VDisplayLoopOutcome runLoop(WindowsVirtualDisplayPort& broker, IPictureSink& sink,
                                HANDLE orderEvent, const std::atomic<bool>& stopRequested,
                                const OnFrameDeliveredFn& onFrameDelivered = {},
                                const OnCursorUpdateFn& onCursorUpdate = {},
                                int64_t* outErrorCode = nullptr,
                                const ControlDispatch& controlDispatch = {});

    uint64_t framesDelivered() const noexcept {
        return framesDelivered_.load(std::memory_order_acquire);
    }

  private:
    void drainCursorLockedFree(const OnCursorUpdateFn& onCursorUpdate) noexcept;

    MappedVDisplayIpc ipc_{};
    PictureStart startSpec_{};
    VDisplayRecoveryLadder ladder_{DisplayStrategy::Auto};
    std::vector<uint8_t> auScratch_;
    std::vector<uint8_t> cursorShapeScratch_;
    uint32_t nextOrderId_ = 1U;
    uint32_t lastCursorShapeGen_ = 0U;
    std::atomic<uint64_t> framesDelivered_{0ULL};
};

} // namespace satellite::screen::win

#endif
