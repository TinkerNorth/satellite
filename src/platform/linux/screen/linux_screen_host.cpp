// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "platform/linux/screen/linux_apps.h"
#include "platform/linux/screen/linux_display_capture_hub.h"
#include "platform/linux/screen/linux_display_topology.h"
#include "platform/linux/screen/linux_encode_pipeline.h"
#include "platform/linux/screen/linux_keep_awake.h"
#include "platform/linux/screen/linux_picture_port.h"
#include "platform/linux/screen/linux_sound.h"
#include "platform/linux/screen/linux_vdisplay.h"
#include "platform/linux/screen/linux_virtual_display_pool.h"

#include <memory>
#include <utility>

namespace satellite::screen::linuxos {

namespace {

class SharedLinuxVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    explicit SharedLinuxVirtualDisplayPort(std::shared_ptr<LinuxVirtualDisplayPort> inner)
        : inner_(std::move(inner)) {}
    VirtualDisplayDriverInfo probeDriver() override { return inner_->probeDriver(); }
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override {
        return inner_->startVirtualDisplay(spec, errorDetail);
    }
    void stopVirtualDisplay() override { inner_->stopVirtualDisplay(); }
    VirtualDisplayState currentState() const override { return inner_->currentState(); }

  private:
    std::shared_ptr<LinuxVirtualDisplayPort> inner_;
};

class SharedLinuxDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit SharedLinuxDisplayTopologyPort(std::shared_ptr<LinuxDisplayTopologyPort> inner)
        : inner_(std::move(inner)) {}
    std::vector<DisplayDescriptor> listDisplays() override { return inner_->listDisplays(); }
    bool supportsBlankingPhysical() const noexcept override {
        return inner_->supportsBlankingPhysical();
    }
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override {
        return inner_->blankPhysicalMonitors(virtualDisplayId, errorDetail);
    }
    bool restorePhysicalMonitors(std::string& errorDetail) override {
        return inner_->restorePhysicalMonitors(errorDetail);
    }
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override {
        return inner_->recoverFromDirtyJournalOnStartup(errorDetail);
    }
    bool physicalMonitorsBlanked() const noexcept override {
        return inner_->physicalMonitorsBlanked();
    }

  private:
    std::shared_ptr<LinuxDisplayTopologyPort> inner_;
};

} // namespace

LinuxOwnedScreenPorts makeLinuxScreenPorts(ScreenHostCallbacks callbacks) {
    LinuxOwnedScreenPorts out;
    auto vdisplay = std::make_shared<LinuxVirtualDisplayPort>();
    auto topology = std::make_shared<LinuxDisplayTopologyPort>(vdisplay);
    out.picture = std::make_unique<LinuxPicturePort>(std::move(callbacks.loadRestoreToken),
                                                     std::move(callbacks.saveRestoreToken),
                                                     vdisplay, topology);
    out.sound = std::make_unique<LinuxSoundPort>();
    out.apps = std::make_unique<LinuxAppsPort>();
    out.cast = std::make_unique<NoCast>();
    out.keepAwake = std::make_unique<LinuxKeepAwakePort>();
    out.virtualDisplay = std::make_unique<SharedLinuxVirtualDisplayPort>(std::move(vdisplay));
    out.topology = std::make_unique<SharedLinuxDisplayTopologyPort>(std::move(topology));
    out.virtualDisplayPool = std::make_unique<LinuxVirtualDisplayPool>();
    out.encodePoolFactories.makeCaptureHub = []() {
        return std::make_unique<LinuxDisplayCaptureHub>();
    };
    out.encodePoolFactories.makeEncodePipeline = []() {
        return std::make_unique<LinuxEncodePipeline>();
    };
    return out;
}

} // namespace satellite::screen::linuxos
