// SPDX-License-Identifier: LGPL-3.0-or-later

// A picture pipeline with no screen and no encoder: frames of the sizes a real one
// would make, at the rate it would make them, every byte known from the frame's
// number. It obeys every order a real one gets. Tests use it, and a development
// build shows it when SATELLITE_SCREEN_SOURCE=synthetic. No decoder can play it.
#pragma once

#include "core/screen/picture_port.h"
#include "core/sys/timed_wake.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace satellite::screen {

class SyntheticPicture final : public IPicturePort {
  public:
    static HostScreen fullHd();

    explicit SyntheticPicture(const HostScreen& screen = fullHd()) : screen_(screen) {}
    ~SyntheticPicture() override { SyntheticPicture::stop(); }
    SyntheticPicture(const SyntheticPicture&) = delete;
    SyntheticPicture& operator=(const SyntheticPicture&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = std::move(changed);
    }
    void orderChanged() noexcept override { wake_.notify(); }

    // The display changed shape.
    void setScreen(const HostScreen& screen);

    // Nothing on the screen moves: an ordinary order waits, and one that is made at
    // once is still made.
    void setStill(bool still) noexcept;
    void setBlocked(bool blocked) noexcept;

    static void fill(std::span<uint8_t> out, uint32_t frame, bool keyframe) noexcept;

  private:
    void run(const PictureStart& what, IPictureSink& sink) noexcept;

    std::mutex screenMutex_; // control calls only
    HostScreen screen_;
    std::function<void()> changed_;
    satellite::TimedWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> still_{false};
    std::atomic<bool> blocked_{false};
    PictureStart activeStart_;
    std::vector<uint8_t> frame_; // the thread's while it runs
    std::thread thread_;
};

} // namespace satellite::screen
