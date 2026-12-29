// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_picture_support_adapter.h"

#include "platform/windows/screen/win_display_probe.h"

#include <utility>

namespace satellite::screen::win {

WinPictureSupportAdapter::WinPictureSupportAdapter(
    std::shared_ptr<WinVirtualDisplayPool> vdisplay,
    std::shared_ptr<WindowsDisplayTopologyPort> topology)
    : vdisplay_(vdisplay ? std::move(vdisplay) : std::make_shared<WinVirtualDisplayPool>()),
      topology_(topology ? std::move(topology)
                         : std::make_shared<WindowsDisplayTopologyPort>(vdisplay_)) {
    if (topology_) {
        topology_->setEmergencyRestoreCallback([this]() { watcher_.invokeCallback(); });
    }
}

WinPictureSupportAdapter::~WinPictureSupportAdapter() {
    if (topology_) { topology_->setEmergencyRestoreCallback(nullptr); }
}

PictureSupport WinPictureSupportAdapter::support() {
    const WinSystemProbeOutcome probe =
        probeWindowsSystem(vdisplay_.get(), topology_.get(), shadersVerified_);
    return buildWindowsPictureSupport(probe, topology_.get());
}

PictureStartResult WinPictureSupportAdapter::start(const PictureStart&, IPictureSink&) {
    PictureStartResult out;
    out.started = false;
    out.stage = PictureStage::Capture;
    out.reason = PictureReason::GraphicsFailed;
    out.detail = "Windows picture streams run exclusively via EncodePipelinePool";
    out.code = static_cast<int64_t>(E_NOTIMPL);
    return out;
}

void WinPictureSupportAdapter::setChangeCallback(std::function<void()> changed) {
    watcher_.setCallback(std::move(changed));
}

bool WinPictureSupportAdapter::restorePhysicalDisplays() {
    std::string err;
    const bool ok = topology_ ? topology_->restorePhysicalMonitors(err) : true;
    watcher_.invokeCallback();
    return ok;
}

} // namespace satellite::screen::win

#endif
