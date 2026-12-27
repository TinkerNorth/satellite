// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardware cursor channel for SatelliteVDisplay.dll.
// Registers IddCxMonitorSetupHardwareCursor (256x256 alpha + XOR cursor support),
// waits on hNewCursorDataEvent, queries IddCxMonitorQueryHardwareCursor3, and
// either publishes cursor shapes/coordinates into VDisplayCursorSection (when
// cursorSeparate == 1) or updates the swap-chain's GPU cursor overlay bitmap.
#pragma once

#include "DeviceContext.h"
#include "core/screen/win_color_math.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace satellite::vdisplay {

struct DriverCursorOverlay {
    bool visible = false;
    satellite::screen::CursorShapeKind kind = satellite::screen::CursorShapeKind::None;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t pitch = 0U;
    uint32_t shapeGen = 0U;
    uint32_t shapeLen = 0U;
    std::array<uint8_t, satellite::screen::VDISPLAY_CURSOR_MAX_SHAPE_BYTES> shapeBytes{};
};

class HardwareCursorChannel {
  public:
    HardwareCursorChannel(DeviceContext* ctx, HANDLE cursorDirtyEvent);
    ~HardwareCursorChannel();
    HardwareCursorChannel(const HardwareCursorChannel&) = delete;
    HardwareCursorChannel& operator=(const HardwareCursorChannel&) = delete;

    NTSTATUS start(IDDCX_MONITOR monitor) noexcept;
    void stop() noexcept;

    void setSeparateChannel(bool separate) noexcept {
        separateChannel_.store(separate, std::memory_order_release);
    }

    // Lock-free seqlock copy of the latest cursor overlay when separateChannel == false.
    bool copySoftwareOverlay(DriverCursorOverlay& out, uint32_t& inOutShapeGen) const noexcept;

  private:
    struct LockFreeOverlayState {
        std::atomic<uint64_t> seq{0ULL};
        DriverCursorOverlay slot{};
        DriverCursorOverlay readerScratch{};
    };

    void cursorLoop();

    DeviceContext* ctx_ = nullptr;
    HANDLE cursorDirtyEvent_ = nullptr;
    IDDCX_MONITOR monitor_ = nullptr;

    HANDLE newCursorEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> separateChannel_{false};
    std::thread cursorThread_;

    std::unique_ptr<LockFreeOverlayState> overlayState_;
    std::vector<uint8_t> queryShapeBuf_;
};

} // namespace satellite::vdisplay
