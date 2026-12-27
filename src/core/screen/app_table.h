// SPDX-License-Identifier: LGPL-3.0-or-later

// The apps' strings, and the numbers the screen's reducer knows them by.
#pragma once

#include "core/screen/screen_director.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

inline constexpr std::string_view DESKTOP_APP_ID = "desktop";

// One app as a platform finds it. All three strings go on the wire as they are;
// `kind` is whatever the platform says and nothing here reads it.
struct FoundApp {
    std::string id = {};
    std::string kind = {};
    std::string name = {};
    bool running = false;
    // Protocol 7 / D-99 additive library metadata (defaults preserve v6 behavior).
    std::string source = "system";     // system | steam | playnite | heroic | lutris | custom
    std::string category = "launcher"; // desktop | launcher | game
    std::optional<uint64_t> steamAppId = std::nullopt; // Steam AppID when source == "steam"
    bool hasArt = false;                               // true when offline capsule/hero/icon exists
    std::string artEtag = {};                          // quoted ETag for /api/screen/apps/{id}/art
    bool closable = true;                 // false for desktop and SteamOS gamescope Steam BPM
    std::string sessionModeHint = "game"; // desktop | game
    bool operator==(const FoundApp&) const = default;
};

// Not thread-safe: its owner keeps it beside the reducer, under the same lock.
//
// An app keeps its number for as long as it is listed or something names it, so a
// record of an ending never comes to mean another app. An app that finds every
// number in use is left out of the list until one is free.
class AppTable {
  public:
    AppTable();

    // Takes the platform's list, in the order to show it. `named` is
    // ScreenDirector::names. Returns how many apps found no room.
    size_t update(const std::vector<FoundApp>& found, const std::function<bool(AppRef)>& named);

    // Among the apps listed now.
    std::optional<AppRef> find(std::string_view id) const;
    // Also of an app that left the list and is still named.
    const FoundApp& entry(AppRef app) const { return entries_[app]; }
    const std::vector<AppRef>& shown() const noexcept { return shown_; }
    AppPresences presences() const noexcept;
    uint32_t revision() const noexcept { return revision_; }

  private:
    std::optional<AppRef> numberFor(std::string_view id,
                                    const std::function<bool(AppRef)>& named) const;
    bool listed(AppRef app) const noexcept;

    std::array<FoundApp, MAX_APPS> entries_; // an empty id: never used
    std::vector<AppRef> shown_;
    uint32_t revision_ = 0;
};

} // namespace satellite::screen
