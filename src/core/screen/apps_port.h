// SPDX-License-Identifier: LGPL-3.0-or-later

// The apps this PC can start and show.
#pragma once

#include "core/screen/app_close_policy.h"
#include "core/screen/app_table.h"

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

// What Satellite looks for besides the desktop, by the contract's `kind`, in the order the
// dashboard lists it. One that IAppsPort::list leaves out is `Not found` there, which is all
// the design says of an app that cannot be had.
struct LookedForApp {
    std::string_view kind;
    std::string_view name;
};
inline constexpr std::array LOOKED_FOR_APPS{
    LookedForApp{"steamBigPicture", "Steam Big Picture"},
    LookedForApp{"playnite", "Playnite"},
};

// Local offline artwork payload returned by IAppsPort::appArt.
struct AppArtFile {
    std::string contentType; // "image/jpeg" or "image/png"
    std::string etag;        // quoted ETag
    std::string bytes;       // raw image bytes
};

// Control calls only, one thread at a time.
class IAppsPort {
  public:
    virtual ~IAppsPort() = default;
    // Controls opt-in discovery of installed local games (Steam/Playnite/Heroic/Lutris).
    virtual void setDiscoverLocalGames(bool /*enabled*/) {}
    // What is installed now, in the order to show it. At most MAX_APPS are shown;
    // the desktop is one of them whether it is listed here or not.
    virtual std::vector<FoundApp> list() = 0;
    // Full discovered local game + launcher catalog without the MAX_APPS = 16 cap
    // (served by GET /api/screen/library). Defaults to list().
    virtual std::vector<FoundApp> library() { return list(); }
    // Local offline artwork for `id` (`variant`: "capsule" | "hero" | "icon").
    // Never performs network I/O; returns std::nullopt when absent.
    virtual std::optional<AppArtFile> appArt(const std::string& /*id*/,
                                             std::string_view /*variant*/) {
        return std::nullopt;
    }
    // Returns once the start was asked for, not once the app is up.
    // The platform's number when it could not be started at all, and only that: what is
    // on a PC is not for a log file, and a platform's own words can name it.
    virtual std::optional<int64_t> start(const std::string& id) = 0;
    virtual void bringForward(const std::string& id) = 0;
    // Requests closing the app (`force == false`: graceful close; `force == true`:
    // escalated termination after verifying process identity and OS-shell denylist).
    virtual AppCloseAttempt askToClose(const std::string& id, bool force) = 0;
    // Cancels an in-flight start when the user closes an app while it is still starting.
    virtual void cancelStart(const std::string& /*id*/, bool /*force*/) {}
    // Runs on any thread whenever `list` would answer differently: an app was
    // found, started or exited. Set once, before the first call; it only signals.
    virtual void setChangeCallback(std::function<void()> changed) = 0;
};

} // namespace satellite::screen
