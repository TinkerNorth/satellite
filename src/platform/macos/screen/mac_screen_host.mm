// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/types.h"
#include "platform/macos/screen/mac_apps_port.h"
#include "platform/macos/screen/mac_display_capture_hub.h"
#include "platform/macos/screen/mac_display_topology.h"
#include "platform/macos/screen/mac_encode_pipeline.h"
#include "platform/macos/screen/mac_keep_awake_port.h"
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"
#include "platform/macos/screen/mac_vdisplay.h"
#include "platform/macos/screen/mac_virtual_display_pool.h"

#include <memory>
#include <string>
#include <utility>

namespace satellite::screen {

namespace {

class SharedMacVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    explicit SharedMacVirtualDisplayPort(std::shared_ptr<MacVirtualDisplayPort> inner)
        : inner_(std::move(inner)) {}
    VirtualDisplayDriverInfo probeDriver() override { return inner_->probeDriver(); }
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override {
        return inner_->startVirtualDisplay(spec, errorDetail);
    }
    void stopVirtualDisplay() override { inner_->stopVirtualDisplay(); }
    VirtualDisplayState currentState() const override { return inner_->currentState(); }

  private:
    std::shared_ptr<MacVirtualDisplayPort> inner_;
};

class SharedMacDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit SharedMacDisplayTopologyPort(std::shared_ptr<MacDisplayTopologyPort> inner)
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
    std::shared_ptr<MacDisplayTopologyPort> inner_;
};

} // namespace

ScreenHostPorts makeMacScreenHostPorts(std::unique_ptr<ICastPort> cast, ILogPort* log) {
    const std::string source = screenSourceFromEnvironment();
    if (usesSyntheticScreen(SATELLITE_VERSION, source)) {
        return ScreenHostPorts::forThisRun(std::move(cast), log);
    }

    std::unique_ptr<ICastPort> castPort = cast ? std::move(cast) : std::make_unique<NoCast>();
    if (usesPatternScreen(SATELLITE_VERSION, source)) {
        // Pattern mode runs the real VideoToolbox encoder without requiring
        // Screen & System Audio Recording permission; pair it with SyntheticSound
        // so automated runs never trigger a system TCC audio prompt.
        return ScreenHostPorts::fromPorts(
            std::make_unique<MacPicturePort>(MacPictureSource::Pattern),
            std::make_unique<SyntheticSound>(), std::make_unique<MacAppsPort>(),
            std::move(castPort), std::make_unique<MacKeepAwakePort>(), log);
    }

    auto vdisplay = std::make_shared<MacVirtualDisplayPort>();
    auto topology = std::make_shared<MacDisplayTopologyPort>(vdisplay);
    EncodePoolFactories poolFactories;
    poolFactories.makeCaptureHub = []() { return std::make_unique<macos::MacDisplayCaptureHub>(); };
    poolFactories.makeEncodePipeline = []() {
        return std::make_unique<macos::MacEncodePipeline>();
    };
    return ScreenHostPorts::fromPorts(
        std::make_unique<MacPicturePort>(MacPictureSource::Display,
                                         MacEncoderMode::HardwarePreferred, vdisplay, topology),
        std::make_unique<MacSoundPort>(), std::make_unique<MacAppsPort>(), std::move(castPort),
        std::make_unique<MacKeepAwakePort>(), log,
        std::make_unique<SharedMacVirtualDisplayPort>(std::move(vdisplay)),
        std::make_unique<SharedMacDisplayTopologyPort>(std::move(topology)),
        std::make_unique<MacVirtualDisplayPool>(), std::move(poolFactories));
}

} // namespace satellite::screen
