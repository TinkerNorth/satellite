// SPDX-License-Identifier: LGPL-3.0-or-later

// Generic shared-ownership wrappers for platform virtual-display and topology
// ports (eliminating 7x duplicate Shared*Port boilerplate across Windows, Linux,
// and macOS) plus the platform-neutral NativeOwnedScreenPorts bundle.
#pragma once

#include "core/ports.h"
#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/display_capture_hub.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"
#include "core/screen/virtual_display_pool.h"
#include "core/screen/virtual_display_port.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace satellite::screen {

// Optional persistence hooks used by platforms that cache an OS consent token
// (for example Linux xdg-desktop-portal ScreenCast restore_token).
struct ScreenHostCallbacks {
    std::function<std::string()> loadRestoreToken;
    std::function<void(const std::string&)> saveRestoreToken;
};

template <typename T> class SharedVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    explicit SharedVirtualDisplayPort(std::shared_ptr<T> inner) : inner_(std::move(inner)) {}
    VirtualDisplayDriverInfo probeDriver() override { return inner_->probeDriver(); }
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override {
        return inner_->startVirtualDisplay(spec, errorDetail);
    }
    void stopVirtualDisplay() override { inner_->stopVirtualDisplay(); }
    VirtualDisplayState currentState() const override { return inner_->currentState(); }

  private:
    std::shared_ptr<T> inner_;
};

template <typename T> class SharedVirtualDisplayPool final : public IVirtualDisplayPool {
  public:
    explicit SharedVirtualDisplayPool(std::shared_ptr<T> inner) : inner_(std::move(inner)) {}
    VirtualDisplayDriverInfo probeDriver() override { return inner_->probeDriver(); }
    uint32_t maxDisplays() const noexcept override { return inner_->maxDisplays(); }
    VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                 VirtualDisplayHandleInfo& outInfo,
                                 std::string& errorDetail) override {
        return inner_->acquire(spec, outInfo, errorDetail);
    }
    bool updateMode(VirtualDisplayHandle handle, const VirtualDisplayAcquireSpec& spec,
                    VirtualDisplayHandleInfo& outInfo, std::string& errorDetail) override {
        return inner_->updateMode(handle, spec, outInfo, errorDetail);
    }
    void release(VirtualDisplayHandle handle) override { inner_->release(handle); }
    std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle handle) const override {
        return inner_->info(handle);
    }
    std::vector<VirtualDisplayHandleInfo> activeDisplays() const override {
        return inner_->activeDisplays();
    }

  private:
    std::shared_ptr<T> inner_;
};

template <typename T> class SharedDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit SharedDisplayTopologyPort(std::shared_ptr<T> inner) : inner_(std::move(inner)) {}
    std::vector<DisplayDescriptor> listDisplays() override { return inner_->listDisplays(); }
    bool supportsBlankingPhysical() const noexcept override {
        return inner_->supportsBlankingPhysical();
    }
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override {
        return inner_->blankPhysicalMonitors(virtualDisplayId, errorDetail);
    }
    bool blankPhysicalMonitorsList(const std::vector<std::string>& activeVirtualDisplayIds,
                                   std::string& errorDetail) override {
        return inner_->blankPhysicalMonitorsList(activeVirtualDisplayIds, errorDetail);
    }
    bool restorePhysicalMonitors(std::string& errorDetail) override {
        return inner_->restorePhysicalMonitors(errorDetail);
    }
    bool restorePhysicalMonitorsEx(std::string& errorDetail,
                                   bool keepActiveVirtualDisplays) override {
        return inner_->restorePhysicalMonitorsEx(errorDetail, keepActiveVirtualDisplays);
    }
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override {
        return inner_->recoverFromDirtyJournalOnStartup(errorDetail);
    }
    bool physicalMonitorsBlanked() const noexcept override {
        return inner_->physicalMonitorsBlanked();
    }
    void setVirtualFramesDelivered(uint64_t frames) noexcept override {
        inner_->setVirtualFramesDelivered(frames);
    }

  private:
    std::shared_ptr<T> inner_;
};

struct NativeOwnedScreenPorts {
    std::unique_ptr<IPicturePort> picture;
    std::unique_ptr<ISoundPort> sound;
    std::unique_ptr<IAppsPort> apps;
    std::unique_ptr<ICastPort> cast;
    std::unique_ptr<IKeepAwakePort> keepAwake;
    std::unique_ptr<IVirtualDisplayPort> virtualDisplay;
    std::unique_ptr<IDisplayTopologyPort> topology;
    std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool;
    EncodePoolFactories encodePoolFactories;
};

// Implemented once per OS in src/platform/{windows,linux,macos}/screen/*_screen_host.*.
NativeOwnedScreenPorts makeNativeScreenPorts(ILogPort* log, const ScreenHostCallbacks& callbacks);

} // namespace satellite::screen
