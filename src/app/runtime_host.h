// SPDX-License-Identifier: LGPL-3.0-or-later
// Cross-platform application composition root shared by Windows, Linux, and
// macOS entry points. Owns the platform-independent service graph, config
// change fan-out, GameStream host, HTTP servers, and the 5 common worker
// threads in strict construction/teardown order.
#pragma once

#include "core/file_notice.h"
#include "core/screen/shared_screen_ports.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct ClipboardMessage;
class ConfigStore;
struct HttpServers;
class IGamepadPort;
class ILogPort;
class IUpdaterPort;
class SessionService;
class UpdateService;
struct UpdateStatusSnapshot;

namespace satellite {
class ConfigEffects;
} // namespace satellite

namespace satellite::screen {
class ICastPort;
class ScreenHostPorts;
class ScreenService;
} // namespace satellite::screen

namespace satellite::app {

struct RuntimeHostConfig {
    IGamepadPort* gamepadPort = nullptr;
    ILogPort* log = nullptr;
    IUpdaterPort* updater = nullptr;
    ConfigStore* configStore = nullptr;
    std::string webDir;
    void (*processBarrier)() = nullptr;
    void (*openScreenPermission)() = nullptr;
    satellite::screen::ScreenHostCallbacks screenCallbacks{};
    // Optional custom screen port builder (used on macOS for makeMacScreenHostPorts).
    // When empty, RuntimeHost uses ScreenHostPorts::forThisRun(...).
    std::function<satellite::screen::ScreenHostPorts(std::unique_ptr<satellite::screen::ICastPort>,
                                                     ILogPort*)>
        makeScreenPorts;
    std::function<void(uint32_t, const ClipboardMessage&)> onClipboard;
    std::function<void()> onBackendFailure;
    std::function<void(int)> onActivePads;
    std::function<void()> onListeningStateChanged;
    std::function<void()> onConfigChanged;
    std::function<void(const UpdateStatusSnapshot&)> onUpdateStatus;
};

class RuntimeHost {
  public:
    explicit RuntimeHost(RuntimeHostConfig config);
    ~RuntimeHost();
    RuntimeHost(const RuntimeHost&) = delete;
    RuntimeHost& operator=(const RuntimeHost&) = delete;

    SessionService& sessions() noexcept;
    satellite::screen::ScreenService& screen() noexcept;
    UpdateService& updates() noexcept;
    HttpServers& httpServers() noexcept;
    // For whoever changes the settings elsewhere than on the page.
    ConfigEffects& effects() noexcept;

    // What whoever sits at the PC has to know of Satellite's own files.
    std::vector<FileNotice> fileNotices();

    // Starts the updater, controller DB, screen service, optional GameStream
    // host, client HTTPS server, and the 5 common worker threads (receiver,
    // admin HTTP, client HTTPS, UDP discovery, mDNS responder). What needs a
    // file that cannot be read at the moment, the settings or a certificate,
    // follows once it can.
    void start();

    // Signals transport shutdown (g_appRunning = false, wakes receiver /
    // discovery / mDNS, stops HTTP servers, and stops the updater). Idempotent.
    // Leaves thread joining to joinWorkers() so platforms can wake OS-specific
    // watcher threads before joining.
    void stopTransport();

    // Joins the 5 common worker threads. Idempotent.
    void joinWorkers();

    // Stops GameStream, ScreenService, ControllerDbService, and closes all
    // active sessions. Idempotent.
    void stopServices();

    // Full ordered shutdown: stopTransport() -> joinWorkers() -> stopServices().
    void shutdown();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::app
