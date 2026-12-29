// SPDX-License-Identifier: LGPL-3.0-or-later

// App & library catalog collaborator for ScreenService.
// Owns AppTable, full discovered libraryApps_, and pinnedAppId_.
// Zero internal locks (table methods expect caller-held `screen.state`; artwork
// & catalogVersion methods delegate directly to IAppsPort off-lock & off-onPort).
#pragma once

#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "core/screen/screen_api.h"
#include "core/screen/screen_domain.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

class ScreenLibraryCatalog {
  public:
    explicit ScreenLibraryCatalog(IAppsPort& appsPort) noexcept : appsPort_(appsPort) {}

    // ---- Lock-free / off-onPort artwork & catalog version ----
    ArtLookupResult lookupArt(std::string_view appId, AppArtVariant variant,
                              std::string_view ifNoneMatch = {}, bool allowFallback = true) const;
    uint64_t catalogVersion() const;
    std::optional<AppArtFile> appArt(const std::string& appId, std::string_view variant) const;

    // ---- Pure synthesis helpers ----
    static void ensureDesktopEntry(std::vector<FoundApp>& fullLib);
    static std::optional<AppRef> findLauncherApp(const AppTable& table) noexcept;

    // ---- Caller-locked (`screen.state`) state operations ----
    const AppTable& table() const noexcept { return apps_; }
    std::optional<AppRef> findLocked(std::string_view appId) const { return apps_.find(appId); }
    const FoundApp& entryLocked(AppRef ref) const { return apps_.entry(ref); }

    std::vector<ShownApp> shownAppsLocked(const ScreenView& view) const;
    LibraryDocument buildLibraryDocumentLocked(uint32_t epoch, uint64_t catalogVer) const;

    void promoteLibraryAppLocked(const std::string& appId, ScreenDomain& domain);

    // Commits a refreshed (found, fullLib) pair under caller-held `screen.state`,
    // preserving pinnedAppId_, updating launcherRef, and returning (leftOut, effects).
    struct RefreshCommit {
        size_t leftOut = 0U;
        DomainEffects effects;
    };
    RefreshCommit commitRefreshLocked(std::vector<FoundApp> found,
                                      const std::vector<FoundApp>& fullLib,
                                      OnGameExit effectiveOnGameExit, uint64_t exitGraceUs,
                                      ScreenDomain& domain);

  private:
    IAppsPort& appsPort_;
    AppTable apps_;
    std::vector<FoundApp> libraryApps_;
    std::string pinnedAppId_;
};

} // namespace satellite::screen
