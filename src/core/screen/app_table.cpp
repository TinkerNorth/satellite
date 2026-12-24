// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/app_table.h"

#include <algorithm>

namespace satellite::screen {

AppTable::AppTable() : shown_{DESKTOP_APP} {
    entries_[DESKTOP_APP] = {std::string(DESKTOP_APP_ID), std::string(DESKTOP_APP_ID), "Desktop",
                             true};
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
