// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_library_catalog.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

ArtLookupResult ScreenLibraryCatalog::lookupArt(std::string_view appId, AppArtVariant variant,
                                                std::string_view ifNoneMatch,
                                                bool allowFallback) const {
    return appsPort_.lookupArt(std::string(appId), appArtVariantName(variant), ifNoneMatch,
                               allowFallback);
}

uint64_t ScreenLibraryCatalog::catalogVersion() const { return appsPort_.catalogVersion(); }

std::optional<AppArtFile> ScreenLibraryCatalog::appArt(const std::string& appId,
                                                       std::string_view variant) const {
    ArtLookupResult res = lookupArt(appId, parseAppArtVariant(variant), {});
    if (res.status == ArtLookupStatus::Found && res.file && !res.file->bytes.empty()) {
        return std::move(res.file);
    }
    return std::nullopt;
}

void ScreenLibraryCatalog::ensureDesktopEntry(std::vector<FoundApp>& fullLib) {
    const bool hasDesktop = std::any_of(fullLib.begin(), fullLib.end(),
                                        [](const FoundApp& a) { return a.id == DESKTOP_APP_ID; });
    if (hasDesktop) { return; }
    FoundApp desktop;
    desktop.id = std::string(DESKTOP_APP_ID);
    desktop.kind = std::string(DESKTOP_APP_ID);
    desktop.name = "Desktop";
    desktop.running = true;
    desktop.source = "system";
    desktop.category = "desktop";
    desktop.closable = false;
    desktop.sessionModeHint = "desktop";
    desktop.sortTitle = "desktop";
    fullLib.insert(fullLib.begin(), std::move(desktop));
}

std::optional<AppRef> ScreenLibraryCatalog::findLauncherApp(const AppTable& table) noexcept {
    for (const AppRef ref : table.shown()) {
        const FoundApp& entry = table.entry(ref);
        if (entry.kind == "steamBigPicture" || entry.kind == "playnite") { return ref; }
    }
    return std::nullopt;
}

std::vector<ShownApp> ScreenLibraryCatalog::shownAppsLocked(const ScreenView& view) const {
    std::vector<ShownApp> out;
    for (const AppRef app : apps_.shown()) {
        ShownApp shown{apps_.entry(app), view.closing[app], view.closeState[app]};
        shown.app.running = view.apps[app].running;
        out.push_back(std::move(shown));
    }
    return out;
}

LibraryDocument ScreenLibraryCatalog::buildLibraryDocumentLocked(uint32_t epoch,
                                                                 uint64_t catalogVer) const {
    LibraryDocument doc;
    doc.catalogVersion = catalogVer;
    doc.epoch = epoch;
    if (!libraryApps_.empty()) {
        doc.apps = libraryApps_;
        for (FoundApp& app : doc.apps) {
            if (const std::optional<AppRef> ref = apps_.find(app.id)) {
                app.running = apps_.entry(*ref).running;
            }
        }
    } else {
        for (const AppRef ref : apps_.shown()) { doc.apps.push_back(apps_.entry(ref)); }
    }
    return doc;
}

void ScreenLibraryCatalog::promoteLibraryAppLocked(const std::string& appId, ScreenDomain& domain) {
    if (apps_.find(appId).has_value()) { return; }
    const auto libIt = std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                    [&](const FoundApp& a) { return a.id == appId; });
    if (libIt == libraryApps_.end()) { return; }
    pinnedAppId_ = libIt->id;
    std::vector<FoundApp> promoted;
    promoted.reserve(MAX_APPS);
    promoted.push_back(*libIt);
    for (const AppRef existing : apps_.shown()) {
        const FoundApp& e = apps_.entry(existing);
        if (e.id != libIt->id && e.id != DESKTOP_APP_ID) { promoted.push_back(e); }
    }
    (void)apps_.update(promoted, [&domain](AppRef app) { return domain.namesApp(app); });
    (void)domain.onAppsUpdated(apps_.presences(), apps_.revision());
}

ScreenLibraryCatalog::RefreshCommit
ScreenLibraryCatalog::commitRefreshLocked(std::vector<FoundApp> found,
                                          const std::vector<FoundApp>& fullLib,
                                          OnGameExit effectiveOnGameExit, uint64_t exitGraceUs,
                                          ScreenDomain& domain) {
    RefreshCommit res;
    libraryApps_ = fullLib;
    if (!pinnedAppId_.empty()) {
        const bool inFound = std::any_of(found.begin(), found.end(), [&](const FoundApp& a) {
            return a.id == pinnedAppId_;
        });
        if (!inFound) {
            const auto libIt = std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                            [&](const FoundApp& a) { return a.id == pinnedAppId_; });
            if (libIt != libraryApps_.end()) { found.insert(found.begin(), *libIt); }
        }
    }
    domain.setOnGameExit(effectiveOnGameExit);
    if (exitGraceUs > 0ULL) { domain.setExitGraceUs(exitGraceUs); }
    res.leftOut = apps_.update(found, [&domain](AppRef app) { return domain.namesApp(app); });
    domain.setLauncherApp(findLauncherApp(apps_));
    res.effects = domain.onAppsUpdated(apps_.presences(), apps_.revision());
    return res;
}

} // namespace satellite::screen
