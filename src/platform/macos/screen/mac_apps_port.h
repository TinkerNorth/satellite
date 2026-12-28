// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS apps adapter: Steam Big Picture, offline multi-launcher discovery
// (Steam, Heroic, Epic, macOS .app game bundles) backed by LibraryIndexService
// (ThreadRole::Background, 5 s debounce, 32 MiB LRU cache), plus development
// apps listed in SATELLITE_SCREEN_DEV_APPS. Never logs app names or paths.
#pragma once

#include "core/screen/apps_port.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

inline constexpr std::string_view STEAM_APP_ID = "steamBigPicture";
inline constexpr std::string_view STEAM_BUNDLE_ID = "com.valvesoftware.steam";

// Splits SATELLITE_SCREEN_DEV_APPS (colon-separated .app bundle paths).
// Returns nothing unless `version` ends with "-dev".
std::vector<std::string> parseDevAppPaths(std::string_view version, std::string_view rawEnv);

// Builds an opaque wire id (`dev:<slug>`) with no path separators.
std::string makeDevAppId(std::string_view bundleId, std::string_view displayName, size_t index);

class MacAppsPort final : public IAppsPort {
  public:
    MacAppsPort();
    MacAppsPort(std::string_view version, std::string_view devAppsEnv);
    ~MacAppsPort() override;
    MacAppsPort(const MacAppsPort&) = delete;
    MacAppsPort& operator=(const MacAppsPort&) = delete;

    void setDiscoverLocalGames(bool enabled) override;
    std::vector<FoundApp> list() override;
    std::vector<FoundApp> library() override;
    std::optional<AppArtFile> appArt(const std::string& id, std::string_view variant) override;
    ArtLookupResult lookupArt(const std::string& id, std::string_view variant,
                              std::string_view ifNoneMatch = {},
                              bool allowFallback = true) override;
    uint64_t catalogVersion() const override;
    void requestLibraryRefresh(bool immediate = false) override;
    std::optional<int64_t> start(const std::string& id) override;
    void bringForward(const std::string& id) override;
    AppCloseAttempt askToClose(const std::string& id, bool force) override;
    void cancelStart(const std::string& id, bool force) override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace satellite::screen
