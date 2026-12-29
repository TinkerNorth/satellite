// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/types.h"
#include "net/udp_media_socket.h"
#ifdef _WIN32
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_apps_port.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_keep_awake.h"
#include "platform/windows/screen/win_virtual_display_pool.h"
#include "platform/windows/screen/windows_picture_port.h"
#elif defined(__linux__)
#include "platform/linux/screen/linux_screen_host.h"
#endif

#include <cstdlib>
#include <string>
#include <utility>

namespace satellite::screen {

std::string screenSourceFromEnvironment() {
#ifdef _MSC_VER
    char* raw = nullptr;
    size_t size = 0;
    if (_dupenv_s(&raw, &size, "SATELLITE_SCREEN_SOURCE") != 0 || raw == nullptr) return {};
    std::string value(raw);
    std::free(raw);
    return value;
#else
    const char* const raw = std::getenv("SATELLITE_SCREEN_SOURCE");
    return raw == nullptr ? std::string() : std::string(raw);
#endif
}

bool usesSyntheticScreen(std::string_view version, std::string_view source) noexcept {
    return version.ends_with("-dev") && source == "synthetic";
}

bool usesPatternScreen(std::string_view version, std::string_view source) noexcept {
    return version.ends_with("-dev") && source == "pattern";
}

ScreenHostPorts ScreenHostPorts::forThisRun(std::unique_ptr<ICastPort> cast, ILogPort* log,
                                            ScreenHostCallbacks callbacks) {
    ScreenHostPorts out =
        make(usesSyntheticScreen(SATELLITE_VERSION, screenSourceFromEnvironment()), log,
             std::move(callbacks));
    if (cast) out.cast_ = std::move(cast);
    return out;
}

#ifdef _WIN32
namespace {

class SharedVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    explicit SharedVirtualDisplayPort(std::shared_ptr<win::WinVirtualDisplayPool> inner)
        : inner_(std::move(inner)) {}
    VirtualDisplayDriverInfo probeDriver() override { return inner_->probeDriver(); }
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override {
        return inner_->startVirtualDisplay(spec, errorDetail);
    }
    void stopVirtualDisplay() override { inner_->stopVirtualDisplay(); }
    VirtualDisplayState currentState() const override { return inner_->currentState(); }

  private:
    std::shared_ptr<win::WinVirtualDisplayPool> inner_;
};

class SharedVirtualDisplayPool final : public IVirtualDisplayPool {
  public:
    explicit SharedVirtualDisplayPool(std::shared_ptr<win::WinVirtualDisplayPool> inner)
        : inner_(std::move(inner)) {}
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
    std::shared_ptr<win::WinVirtualDisplayPool> inner_;
};

class SharedDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit SharedDisplayTopologyPort(std::shared_ptr<win::WindowsDisplayTopologyPort> inner)
        : inner_(std::move(inner)) {}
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

  private:
    std::shared_ptr<win::WindowsDisplayTopologyPort> inner_;
};

} // namespace
#endif

ScreenHostPorts ScreenHostPorts::make(bool synthetic, ILogPort* log,
                                      ScreenHostCallbacks callbacks) {
    ScreenHostPorts out;
    if (synthetic) {
        callbacks = {};
        out.picture_ = std::make_unique<SyntheticPicture>();
        out.sound_ = std::make_unique<SyntheticSound>();
        out.apps_ = std::make_unique<DesktopOnly>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<NoKeepAwake>();
        out.virtualDisplay_ = std::make_unique<NullVirtualDisplayPort>();
        out.topology_ = std::make_unique<NullDisplayTopologyPort>();
    } else {
#ifdef _WIN32
        callbacks = {};
        auto vdisplay = std::make_shared<win::WinVirtualDisplayPool>();
        auto topology = std::make_shared<win::WindowsDisplayTopologyPort>(vdisplay);
        out.picture_ = std::make_unique<win::WindowsPicturePort>(vdisplay, topology);
        out.sound_ = std::make_unique<WasapiSoundPort>(log);
        out.apps_ = std::make_unique<WinAppsPort>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<WinKeepAwakePort>(log);
        out.virtualDisplay_ = std::make_unique<SharedVirtualDisplayPort>(vdisplay);
        auto* rawVdisplay = vdisplay.get();
        out.virtualDisplayPool_ = std::make_unique<SharedVirtualDisplayPool>(std::move(vdisplay));
        out.topology_ = std::make_unique<SharedDisplayTopologyPort>(std::move(topology));
        out.encodePoolFactories_.makeCaptureHub = [rawVdisplay]() {
            return std::make_unique<win::WinDisplayCaptureHub>(rawVdisplay);
        };
        out.encodePoolFactories_.makeEncodePipeline = []() {
            return std::make_unique<win::WinEncodePipeline>();
        };
        out.encodePoolFactories_.probeAdapters = []() {
            std::vector<EncodeAdapterCapacity> caps;
            const win::WinDisplaySnapshot snap = win::probePrimaryDisplay();
            uint32_t idx = 0U;
            for (const auto& ad : snap.allAdapters) {
                if (ad.isSoftwareAdapter) continue;
                EncodeAdapterCapacity c;
                c.adapterIndex = idx++;
                c.primary = ad.isDisplayOwner || (c.adapterIndex == 0U);
                c.hardwareEncodeAvailable = true;
                c.maxConcurrentSessions = 8U;
                caps.push_back(c);
            }
            if (caps.empty()) {
                caps.push_back(EncodeAdapterCapacity{0U, true, false, 8U, 0U, 0.0});
            }
            return caps;
        };
#elif defined(__linux__)
        linuxos::LinuxOwnedScreenPorts native = linuxos::makeLinuxScreenPorts(std::move(callbacks));
        out.picture_ = std::move(native.picture);
        out.sound_ = std::move(native.sound);
        out.apps_ = std::move(native.apps);
        out.cast_ = std::move(native.cast);
        out.keepAwake_ = std::move(native.keepAwake);
        out.virtualDisplay_ = native.virtualDisplay ? std::move(native.virtualDisplay)
                                                    : std::make_unique<NullVirtualDisplayPort>();
        out.topology_ = native.topology ? std::move(native.topology)
                                        : std::make_unique<NullDisplayTopologyPort>();
        out.virtualDisplayPool_ = std::move(native.virtualDisplayPool);
        out.encodePoolFactories_ = std::move(native.encodePoolFactories);
#else
        callbacks = {};
        out.picture_ = std::make_unique<NoPicture>();
        out.sound_ = std::make_unique<NoSound>();
        out.apps_ = std::make_unique<DesktopOnly>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<NoKeepAwake>();
        out.virtualDisplay_ = std::make_unique<NullVirtualDisplayPort>();
        out.topology_ = std::make_unique<NullDisplayTopologyPort>();
#endif
    }
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    return out;
}

ScreenHostPorts ScreenHostPorts::fromPorts(std::unique_ptr<IPicturePort> picture,
                                           std::unique_ptr<ISoundPort> sound,
                                           std::unique_ptr<IAppsPort> apps,
                                           std::unique_ptr<ICastPort> cast,
                                           std::unique_ptr<IKeepAwakePort> keepAwake, ILogPort* log,
                                           std::unique_ptr<IVirtualDisplayPort> virtualDisplay,
                                           std::unique_ptr<IDisplayTopologyPort> topology,
                                           std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool,
                                           EncodePoolFactories encodePoolFactories) {
    ScreenHostPorts out;
    out.picture_ = std::move(picture);
    out.sound_ = std::move(sound);
    out.apps_ = std::move(apps);
    out.cast_ = std::move(cast);
    out.keepAwake_ = std::move(keepAwake);
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    out.virtualDisplay_ =
        virtualDisplay ? std::move(virtualDisplay) : std::make_unique<NullVirtualDisplayPort>();
    out.topology_ = topology ? std::move(topology) : std::make_unique<NullDisplayTopologyPort>();
    out.virtualDisplayPool_ = std::move(virtualDisplayPool);
    out.encodePoolFactories_ = std::move(encodePoolFactories);
    return out;
}

ScreenPorts ScreenHostPorts::refs() const {
    return {*picture_,
            *sound_,
            *apps_,
            *cast_,
            *keepAwake_,
            *socket_,
            virtualDisplay_.get(),
            topology_.get(),
            virtualDisplayPool_.get(),
            encodePoolFactories_};
}

} // namespace satellite::screen
