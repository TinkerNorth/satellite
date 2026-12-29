// SPDX-License-Identifier: LGPL-3.0-or-later

// Thin Windows IPicturePort support/watcher/restore adapter (~85L).
// Replaces legacy WindowsPicturePort inside ScreenHostPorts once all live
// capture & encode streams run through EncodePipelinePool
// (WinDisplayCaptureHub + WinEncodePipeline).
#pragma once

#ifdef _WIN32

#include "core/screen/picture_port.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_display_watcher.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <atomic>
#include <functional>
#include <memory>

namespace satellite::screen::win {

class WinPictureSupportAdapter final : public IPicturePort {
  public:
    WinPictureSupportAdapter(std::shared_ptr<WinVirtualDisplayPool> vdisplay,
                             std::shared_ptr<WindowsDisplayTopologyPort> topology);
    ~WinPictureSupportAdapter() override;
    WinPictureSupportAdapter(const WinPictureSupportAdapter&) = delete;
    WinPictureSupportAdapter& operator=(const WinPictureSupportAdapter&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    void stop() override {}
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override {}
    bool restorePhysicalDisplays() override;

    void notifySupportChangedAsync() noexcept { watcher_.notifyAsync(); }

  private:
    std::shared_ptr<WinVirtualDisplayPool> vdisplay_;
    std::shared_ptr<WindowsDisplayTopologyPort> topology_;
    WinDisplayWatcher watcher_;
    std::atomic<bool> shadersVerified_{false};
};

} // namespace satellite::screen::win

#endif
