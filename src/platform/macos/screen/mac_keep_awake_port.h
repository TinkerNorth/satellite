// SPDX-License-Identifier: LGPL-3.0-or-later

// Holds the display awake on macOS via an IOKit power assertion while a
// picture is shown.
#pragma once

#include "core/screen/keep_awake_port.h"

#include <atomic>
#include <cstdint>
#include <mutex>

namespace satellite::screen {

class MacKeepAwakePort final : public IKeepAwakePort {
  public:
    MacKeepAwakePort() = default;
    ~MacKeepAwakePort() override { MacKeepAwakePort::hold(false); }
    MacKeepAwakePort(const MacKeepAwakePort&) = delete;
    MacKeepAwakePort& operator=(const MacKeepAwakePort&) = delete;

    void hold(bool awake) override;
    bool isHeld() const noexcept { return held_.load(std::memory_order_acquire); }

  private:
    std::mutex mutex_;
    uint32_t assertionId_ = 0U;
    std::atomic<bool> held_{false};
};

} // namespace satellite::screen
