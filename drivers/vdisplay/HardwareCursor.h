// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardware cursor channel for SatelliteVDisplay.dll.
// Registers IddCxMonitorSetupHardwareCursor2 (256x256 alpha + XOR cursor support),
// waits on hNewCursorDataEvent, queries IddCxMonitorQueryHardwareCursor3, and
// either publishes cursor shapes/coordinates into VDisplayCursorSection (when
// cursorSeparate == 1) or updates the swap-chain's GPU cursor overlay bitmap.
#pragma once

#include "DeviceContext.h"
#include "core/screen/win_color_math.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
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
    std::vector<uint8_t> shapeBytes;
};

class HardwareCursorChannel {
  public:
    using OnCursorDirtyCallback = std::function<void()>;

    HardwareCursorChannel(DeviceContext* ctx, OnCursorDirtyCallback onDirty) noexcept;
    ~HardwareCursorChannel();
    HardwareCursorChannel(const HardwareCursorChannel&) = delete;
    HardwareCursorChannel& operator=(const HardwareCursorChannel&) = delete;

    NTSTATUS start(IDDCX_MONITOR monitor) noexcept;
    void stop() noexcept;

    void setSeparateChannel(bool separate) noexcept {
        separateChannel_.store(separate, std::memory_order_release);
    }

    // Copies the latest cursor overlay for software blending when separateChannel == false.
    bool copySoftwareOverlay(DriverCursorOverlay& out, uint32_t& inOutShapeGen) const;

  private:
    void cursorLoop();

    DeviceContext* ctx_ = nullptr;
    OnCursorDirtyCallback onDirty_;
    IDDCX_MONITOR monitor_ = nullptr;

    HANDLE newCursorEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> separateChannel_{false};
    std::thread cursorThread_;

    mutable std::mutex overlayMtx_;
    DriverCursorOverlay overlay_;
    std::vector<uint8_t> queryShapeBuf_;
};

} // namespace satellite::vdisplay
