// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/app_table.h"

#include <algorithm>
#include <cctype>

namespace satellite::screen {

namespace {

int libraryRank(const FoundApp& app) noexcept {
    if (app.id == DESKTOP_APP_ID || app.category == "desktop") return 0;
    if (app.category == "launcher" || app.id == "steamBigPicture" || app.id == "playnite") {
        return 1;
    }
    return 2;
}

} // namespace

std::string normalizeSortTitle(std::string_view title) {
    std::string out;
    out.reserve(title.size());
    bool pendingSpace = false;
    for (const char ch : title) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isspace(uch) != 0) {
            if (!out.empty()) pendingSpace = true;
            continue;
        }
        if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        if (uch >= 'A' && uch <= 'Z') {
            out.push_back(static_cast<char>(uch - 'A' + 'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

void sortLibraryApps(std::vector<FoundApp>& apps) {
    std::stable_sort(apps.begin(), apps.end(), [](const FoundApp& a, const FoundApp& b) {
        const int rankA = libraryRank(a);
        const int rankB = libraryRank(b);
        if (rankA != rankB) return rankA < rankB;
        if (a.running != b.running) return a.running > b.running;
        if (rankA == 2) {
            if (a.lastPlayed != b.lastPlayed) return a.lastPlayed > b.lastPlayed;
            if (a.playtimeMinutes != b.playtimeMinutes) {
                return a.playtimeMinutes > b.playtimeMinutes;
            }
        }
        const std::string keyA = normalizeSortTitle(
            a.sortTitle.empty() ? std::string_view(a.name) : std::string_view(a.sortTitle));
        const std::string keyB = normalizeSortTitle(
            b.sortTitle.empty() ? std::string_view(b.name) : std::string_view(b.sortTitle));
        if (keyA != keyB) return keyA < keyB;
        return a.id < b.id;
    });
}

AppTable::AppTable() : shown_{DESKTOP_APP} {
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
    entries_[DESKTOP_APP] = std::move(desktop);
}

bool AppTable::listed(AppRef app) const noexcept {
    return std::find(shown_.begin(), shown_.end(), app) != shown_.end();
}

std::optional<AppRef> AppTable::find(std::string_view id) const {
    for (const AppRef app : shown_) {
        if (entries_[app].id == id) return app;
    }
    return std::nullopt;
}

// `shown_` already holds only what the new list has taken so far.
std::optional<AppRef> AppTable::numberFor(std::string_view id,
                                          const std::function<bool(AppRef)>& named) const {
    for (AppRef app = 0; app < MAX_APPS; app++) {
        if (entries_[app].id == id) return app;
    }
    for (AppRef app = DESKTOP_APP + 1; app < MAX_APPS; app++) {
        if (!listed(app) && !named(app)) return app;
    }
    return std::nullopt;
}

size_t AppTable::update(const std::vector<FoundApp>& found,
                        const std::function<bool(AppRef)>& named) {
    const std::vector<AppRef> shownBefore = shown_;
    const std::array<FoundApp, MAX_APPS> entriesBefore = entries_;
    shown_.clear();
    const auto isDesktop = [](const FoundApp& app) { return app.id == DESKTOP_APP_ID; };
    if (std::none_of(found.begin(), found.end(), isDesktop)) shown_.push_back(DESKTOP_APP);

    // An app that had a number keeps it, so those are settled before a new app
    // looks for a free one.
    std::vector<FoundApp> apps;
    for (const FoundApp& app : found) {
        const auto same = [&app](const FoundApp& seen) { return seen.id == app.id; };
        if (!app.id.empty() && std::none_of(apps.begin(), apps.end(), same)) apps.push_back(app);
    }
    const auto known = [&entriesBefore](std::string_view id) {
        const auto same = [id](const FoundApp& entry) { return entry.id == id; };
        return std::any_of(entriesBefore.begin(), entriesBefore.end(), same);
    };
    const auto stays = [&](AppRef app) {
        const auto same = [&](const FoundApp& next) { return next.id == entriesBefore[app].id; };
        return named(app) || std::any_of(apps.begin(), apps.end(), same);
    };
    size_t leftOut = 0;
    for (const FoundApp& app : apps) {
        const std::optional<AppRef> number =
            known(app.id) ? numberFor(app.id, named) : numberFor(app.id, stays);
        if (!number) {
            leftOut++;
            continue;
        }
        entries_[*number] = app;
        shown_.push_back(*number);
    }
    const auto readsTheSame = [](const FoundApp& a, const FoundApp& b) {
        return a.id == b.id && a.kind == b.kind && a.name == b.name;
    };
    const bool same =
        shown_ == shownBefore && std::equal(entries_.begin(), entries_.end(), entriesBefore.begin(),
                                            entriesBefore.end(), readsTheSame);
    if (!same) revision_++;
    return leftOut;
}

AppPresences AppTable::presences() const noexcept {
    AppPresences out{};
    for (const AppRef app : shown_) out[app] = {true, entries_[app].running};
    out[DESKTOP_APP] = {true, true};
    return out;
}

} // namespace satellite::screen
