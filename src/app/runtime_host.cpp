// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/runtime_host.h"

#include "adapters/audio/opus_codec.h"
#include "adapters/client_adapter.h"
#include "adapters/controller_db_adapter.h"
#include "adapters/crash_adapter.h"
#include "app/audio_settings.h"
#include "app/cast_host.h"
#include "app/cast_media_bridge.h"
#include "app/patient_start.h"
#include "app/screen_host.h"
#include "app/screen_service.h"
#include "app/screen_settings.h"
#include "config.h"
#include "core/config_effects.h"
#include "core/config_store.h"
#include "core/controller_db_service.h"
#include "core/file_util.h"
#include "core/ipv4_util.h"
#include "core/screen/gf_kernel.h"
#include "core/session_service.h"
#include "core/sha256_provider.h"
#include "core/update_service.h"
#include "gamestream/gs_satellite_adapter.h"
#include "globals.h"
#include "net/atomic_file.h"
#include "net/config_io.h"
#include "net/discovery.h"
#include "net/local_iface.h"
#include "net/machine_id.h"
#include "net/mdns_responder.h"
#include "net/pin_rotation.h"
#include "net/receiver.h"
#include "net/routes_admin.h"
#include "net/session_crypto.h"
#include "net/sha256_util.h"
#include "net/webserver.h"
#include "updater_adapter.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace satellite::app {

namespace {

satellite::screen::ScreenWaits defaultScreenWaits() {
    satellite::screen::ScreenWaits waits;
    waits.launcherHandoffGrace =
        std::chrono::microseconds(satellite::screen::LAUNCHER_HANDOFF_GRACE_US);
    return waits;
}

satellite::screen::ScreenHostPorts
buildScreenPorts(const RuntimeHostConfig& cfg,
                 const std::shared_ptr<satellite::cast::CastMediaBridge>& castMedia) {
    auto cast = satellite::cast::castPort(SATELLITE_VERSION, castMedia);
    if (cfg.makeScreenPorts) { return cfg.makeScreenPorts(std::move(cast), cfg.log); }
    return satellite::screen::ScreenHostPorts::forThisRun(std::move(cast), cfg.log,
                                                          cfg.screenCallbacks);
}

satellite::gamestream::GameStreamSatelliteOptions buildGameStreamOptions() {
    satellite::gamestream::GameStreamSatelliteOptions gsOpts;
    gsOpts.isolatedTrustDir = configFolder() / "gamestream";
    gsOpts.refreshIdentity = [](satellite::gamestream::HostIdentity& id) {
        id.uniqueId = satellite::gamestream::formatMachineIdAsUuid(ensureMachineId());
        char hostBuf[128] = {};
        if (netGetHostname(hostBuf, sizeof(hostBuf)) && hostBuf[0] != '\0') {
            id.hostName = hostBuf;
        }
        const std::string iface = g_configStore->current()->networkInterface;
        uint32_t ipv4 = 0U;
        if (resolveBoundIPv4(iface, ipv4)) { id.localIp = satellite::formatIPv4Nbo(ipv4); }
        const std::string mac = primaryMacAddress(iface);
        if (!mac.empty()) { id.macAddress = mac; }
    };
    return gsOpts;
}

} // namespace

struct RuntimeHost::Impl {
    ConfigStore& configStore;
    ClientAdapter clientAdapter;
    satellite::screen::ScreenEpoch screenEpoch;
    satellite::audio::OpusCodecFactory audioCodecs;
    SessionService sessions;
    std::shared_ptr<satellite::cast::CastMediaBridge> castMedia;
    satellite::screen::ScreenHostPorts screenPorts;
    satellite::screen::ScreenService screen;
    UpdateService updates;
    ControllerDbAdapter controllerDbAdapter;
    satellite::ControllerDbService controllerDb;
    satellite::gamestream::GameStreamSatelliteAdapter gamestream;
    PinRotation pins;
    satellite::ConfigEffects effects;
    HttpServers servers;
    RouteServices routeServices;
    std::function<void()> onFileNotices;
    std::mutex certificateMtx;
    std::optional<FileNotice> certificateNotice;
    PatientStart starts;
    std::atomic<bool> isServing{false};

    std::thread recvThread;
    std::thread adminThread;
    std::thread clientThread;
    std::thread discThread;
    std::thread mdnsThread;

    bool started = false;
    bool transportStopped = false;
    bool servicesStopped = false;

    explicit Impl(RuntimeHostConfig&& cfg)
        : configStore(*cfg.configStore), screenEpoch(screenEpochStart()),
          sessions(*cfg.gamepadPort, clientAdapter, *cfg.log, deriveSessionKey, &audioCodecs,
                   cfg.processBarrier),
          castMedia(std::make_shared<satellite::cast::CastMediaBridge>()),
          screenPorts(buildScreenPorts(cfg, castMedia)),
          screen(screenPorts.refs(), screenSettingsFromConfig(), sessions, screenEpoch, *cfg.log,
                 satellite::screen::fastestGfKernel().multiplyAdd, defaultScreenWaits(), castMedia),
          updates(*cfg.updater, *cfg.log, configStore),
          controllerDbAdapter(satellite::pathFromUtf8(cfg.webDir) / "controllers" / "v1",
                              configFolder(), controllerDbHttpGet,
                              [](const std::filesystem::path& path, const std::string& bytes) {
                                  return satellite::atomicWriteFilePath(path, bytes);
                              }),
          controllerDb(controllerDbAdapter, *cfg.log, configStore),
          gamestream(buildGameStreamOptions(), sessions, &screen, cfg.log),
          effects({&setAutoStart, &satellite::crash::setEnabled},
                  {satellite::startsAtLogin(false, autoStartOwner()), satellite::crash::active()}),
          routeServices{
              sessions,
              pins,
              &updates,
              &controllerDb,
              &screen,
              cfg.openScreenPermission,
              &gamestream,
              [this] { return clientCertSha256Hex(servers); },
              &satellite::crash::active,
              &effects,
              &triggerSystemSleep,
              [this] { return fileNotices(); },
          },
          onFileNotices(cfg.onConfigChanged),
          starts({[this] { return startServices(); }, [this] { return startGameStream(); },
                  [this] { return startClientApi(); }}) {
        g_webPort = configStore.current()->webPort;
        satellite::setSha256Provider(&satellite::net::sha256Chunks);
        sessions.setRandomBytes(fillRandomBytes);
        sessions.setKeyDeriverEx(deriveSessionKeyEx);
        sessions.setAudioPolicy(audioPolicyFromConfig);
        sessions.setMousePolicy(mouseControlAllowedFromConfig);
        sessions.setKeyboardPolicy(keyboardControlAllowedFromConfig);
        sessions.setClipboardPolicy(clipboardSyncAllowedFromConfig);
        if (cfg.onClipboard) { sessions.setClipboardCallback(std::move(cfg.onClipboard)); }
        sessions.setSessionModeCallback([this](uint32_t, const SessionModeMessage& msg) {
            screen.setSessionModeFromClient(msg.mode == SESSION_MODE_GAME
                                                ? satellite::screen::SessionModeKind::Game
                                                : satellite::screen::SessionModeKind::Desktop);
        });
        sessions.setScreenHost({[this] { return screen.mediaSupport(); }, screenAllowedFromConfig,
                                &screenEpoch, &clientAdapter.screenNoticePort(), &screen});
        sessions.setSessionWakeCallback(wakeMaintenance);
        if (cfg.onBackendFailure) {
            sessions.setBackendFailureCallback(std::move(cfg.onBackendFailure));
        }
        if (cfg.onActivePads) { sessions.setActivePadsCallback(std::move(cfg.onActivePads)); }
        if (cfg.onListeningStateChanged) {
            setListeningStateCallback(std::move(cfg.onListeningStateChanged));
        }

        auto lastNetworkIface =
            std::make_shared<std::string>(configStore.current()->networkInterface);
        auto lastGamestream = std::make_shared<bool>(configStore.current()->gamestreamHost);
        auto ifaceMtx = std::make_shared<std::mutex>();
        auto onConfigChanged = std::move(cfg.onConfigChanged);
        configStore.setChangeCallback([&store = configStore, lastNetworkIface, lastGamestream,
                                       ifaceMtx, onConfigChanged = std::move(onConfigChanged)] {
            wakeDiscovery();
            const auto cur = store.current();
            bool mdnsChanged = false;
            {
                std::lock_guard<std::mutex> lk(*ifaceMtx);
                if (*lastNetworkIface != cur->networkInterface) {
                    *lastNetworkIface = cur->networkInterface;
                    mdnsChanged = true;
                }
                if (*lastGamestream != cur->gamestreamHost) {
                    *lastGamestream = cur->gamestreamHost;
                    mdnsChanged = true;
                }
            }
            if (mdnsChanged) requestMdnsRejoin();
            if (onConfigChanged) onConfigChanged();
        });

        if (cfg.onUpdateStatus) { updates.setStatusCallback(std::move(cfg.onUpdateStatus)); }
    }

    // Nothing that goes by the settings runs before they are known: with the defaults, every
    // paired device would be turned away and forget this PC, and what was switched off be on.
    bool startServices() {
        if (!configStore.isKnown()) return false;
        effects.apply(configStore);
        updates.start();
        controllerDb.start();
        screen.start();
        recvThread = std::thread(receiverThread, std::ref(sessions), std::ref(clientAdapter));
        discThread = std::thread(discoveryThread, INADDR_BROADCAST);
        mdnsThread = std::thread(mdnsResponderThread);
        isServing = true;
        return true;
    }

    bool startGameStream() {
        if (!configStore.isKnown()) return false;
        const std::shared_ptr<const Config> cfg = configStore.current();
        if (!cfg->gamestreamHost) return true;
        if (ensureMachineId().empty()) return false;
        const bool isStarted = gamestream.start(static_cast<uint16_t>(cfg->gamestreamHttpPort),
                                                cfg->gamestreamAllowDoubleRefresh);
        if (onFileNotices) onFileNotices();
        const std::optional<FileNotice> notice = gamestream.host().trustStore().notice();
        const bool isForAFile = notice && rowOf(notice->trouble).lasts;
        return isStarted || !isForAFile; // waiting changes nothing else
    }

    bool startClientApi() {
        if (!configStore.isKnown()) return false;
        const ClientServerStart opened = openClientServer(servers);
        tellOfCertificate(opened.notice);
        if (!opened.isReady) return !opened.notice; // waiting changes nothing else
        clientThread = std::thread(clientApiThread, std::ref(servers.client), routeServices);
        return true;
    }

    void tellOfCertificate(const std::optional<FileNotice>& notice) {
        {
            const std::lock_guard<std::mutex> lk(certificateMtx);
            if (certificateNotice == notice) return;
            certificateNotice = notice;
        }
        logMsg(notice ? LogLevel::WARN : LogLevel::INFO, "client",
               notice ? logLineOf(*notice) : std::string("The certificate can be read again"));
        if (onFileNotices) onFileNotices();
    }

    std::vector<FileNotice> fileNotices() {
        std::vector<FileNotice> out = configStore.notices();
        const auto add = [&out](const std::optional<FileNotice>& notice) {
            if (notice) out.push_back(*notice);
        };
        {
            const std::lock_guard<std::mutex> lk(certificateMtx);
            add(certificateNotice);
        }
        if (configStore.gamestreamHost()) add(gamestream.host().trustStore().notice());
        return out;
    }

    void onSettingsTakenOver(const Config& before) {
        if (isServing) tellOfNewSettings(routeServices, before, *configStore.current());
        starts.nudge();
    }
};

RuntimeHost::RuntimeHost(RuntimeHostConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

RuntimeHost::~RuntimeHost() { shutdown(); }

SessionService& RuntimeHost::sessions() noexcept { return impl_->sessions; }
satellite::screen::ScreenService& RuntimeHost::screen() noexcept { return impl_->screen; }
UpdateService& RuntimeHost::updates() noexcept { return impl_->updates; }
HttpServers& RuntimeHost::httpServers() noexcept { return impl_->servers; }
ConfigEffects& RuntimeHost::effects() noexcept { return impl_->effects; }
std::vector<FileNotice> RuntimeHost::fileNotices() { return impl_->fileNotices(); }

void RuntimeHost::start() {
    if (impl_->started) return;
    impl_->started = true;
    impl_->controllerDb.load();
    impl_->configStore.setTakenOverCallback(
        [impl = impl_.get()](const Config& before) { impl->onSettingsTakenOver(before); });
    impl_->starts.start();
    impl_->adminThread = std::thread(adminHttpThread, std::ref(impl_->servers.admin),
                                     impl_->routeServices, &impl_->servers.client);
}

void RuntimeHost::stopTransport() {
    if (impl_->transportStopped) return;
    impl_->transportStopped = true;
    impl_->configStore.setTakenOverCallback({});
    impl_->starts.stop();
    g_appRunning = false;
    wakeReceiver();
    wakeDiscovery();
    wakeMdnsResponder();
    stopHttpServers(impl_->servers);
    impl_->updates.stop();
}

void RuntimeHost::joinWorkers() {
    if (impl_->recvThread.joinable()) impl_->recvThread.join();
    if (impl_->adminThread.joinable()) impl_->adminThread.join();
    if (impl_->clientThread.joinable()) impl_->clientThread.join();
    if (impl_->discThread.joinable()) impl_->discThread.join();
    if (impl_->mdnsThread.joinable()) impl_->mdnsThread.join();
}

void RuntimeHost::stopServices() {
    if (impl_->servicesStopped) return;
    impl_->servicesStopped = true;
    impl_->configStore.setChangeCallback({});
    impl_->gamestream.stop();
    impl_->screen.setChangeCallback({});
    impl_->screen.stop();
    impl_->controllerDb.stop();
    impl_->sessions.closeAllSessions();
}

void RuntimeHost::shutdown() {
    stopTransport();
    joinWorkers();
    stopServices();
}

} // namespace satellite::app
