// SPDX-License-Identifier: LGPL-3.0-or-later

// Wayland screen capture via xdg-desktop-portal ScreenCast (org.freedesktop.portal.ScreenCast
// over runtime-loaded libdbus-1.so.3) and PipeWire (runtime-loaded libpipewire-0.3.so.0).
//
// Negotiates SPA_DATA_DmaBuf (zero-copy) with automatic fallback to SPA_DATA_MemFd
// and SPA_DATA_MemPtr. Persists opaque restore_token (persist_mode = 2) and NEVER
// opens an interactive picker unless explicitly triggered by operator consent.
#pragma once

#include "platform/linux/screen/dbus_runtime.h"
#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_capture.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

struct PortalProbeResult {
    bool portalAvailable = false;
    bool pipeWireAvailable = false;
    uint32_t cachedWidth = 0;
    uint32_t cachedHeight = 0;
    uint32_t cachedRefreshHz = 60;
};

struct PortalConsentResult {
    bool granted = false;
    PictureReason reason = PictureReason::NotPermitted;
    std::string detail;
    int64_t code = 0;
    std::string restoreToken;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
};

class PortalPipeWireCapture final : public ILinuxCapture {
  public:
    using LoadTokenFn = std::function<std::string()>;
    using SaveTokenFn = std::function<void(const std::string&)>;

    PortalPipeWireCapture(LoadTokenFn loadToken, SaveTokenFn saveToken);
    ~PortalPipeWireCapture() override;
    PortalPipeWireCapture(const PortalPipeWireCapture&) = delete;
    PortalPipeWireCapture& operator=(const PortalPipeWireCapture&) = delete;

    // Non-interactive probe: verifies org.freedesktop.portal.ScreenCast and
    // libpipewire-0.3.so.0 without ever opening a desktop picker.
    PortalProbeResult probe() const;

    // Explicit interactive consent (Choose screen / Check now on Wayland).
    // Persists returned restore_token via saveToken_ callback (never logged).
    PortalConsentResult requestInteractiveConsent();

    void setPreferDmaBuf(bool prefer) noexcept { preferDmaBuf_ = prefer; }

    PictureStartResult start(const CaptureCallbacks& callbacks) override;

    // Connects directly to a PipeWire ScreenCast node ID created by a
    // compositor virtual display (KWin StreamVirtualOutput / Mutter RecordVirtual)
    // or SteamOS Gamescope without opening an xdg-desktop-portal session.
    PictureStartResult startWithDirectNode(uint32_t nodeId, uint32_t hintWidth, uint32_t hintHeight,
                                           const CaptureCallbacks& callbacks);

    // Discovers a live Gamescope PipeWire video source node (`node.name == "gamescope"`,
    // `media.class == "Video/Source"`) via PipeWire registry without prompting a portal.
    // Returns 0 when PipeWire is unavailable or no gamescope video node is published.
    static uint32_t discoverGamescopeNodeId();
    void stopProduction() override;
    void stop() override;

  private:
    struct PortalSessionInfo {
        bool ok = false;
        PictureReason reason = PictureReason::GraphicsFailed;
        std::string detail;
        int64_t code = 0;
        std::string sessionHandle;
        std::string restoreToken;
        uint32_t nodeId = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        int pipeWireFd = -1;
    };

    PortalSessionInfo openPortalSession(const std::string& savedToken, bool interactive,
                                        DbusPrivateConnection& bus);
    void closePortalSession(DbusPrivateConnection& bus, const std::string& sessionHandle);
    void runSessionMonitor();

    LoadTokenFn loadToken_;
    SaveTokenFn saveToken_;

    mutable std::mutex cacheMtx_;
    uint32_t cachedWidth_ = 0;
    uint32_t cachedHeight_ = 0;
    uint32_t cachedRefreshHz_ = 60;
    bool preferDmaBuf_ = true;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
