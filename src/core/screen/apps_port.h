// SPDX-License-Identifier: LGPL-3.0-or-later

// The apps this PC can start and show.
#pragma once

#include "core/screen/app_close_policy.h"
#include "core/screen/app_table.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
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

// Local offline artwork variants served by GET /api/screen/apps/{id}/art (D-104).
// `Capsule` stays intact as the canonical enum name alongside `Cover` alias.
enum class AppArtVariant : uint8_t {
    Capsule = 0,
    Cover = Capsule,
    Hero = 1,
    Logo = 2,
    Icon = 3,
};

inline constexpr size_t APP_ART_VARIANT_COUNT = 4U;

inline constexpr size_t appArtVariantIndex(AppArtVariant variant) noexcept {
    const auto idx = static_cast<size_t>(variant);
    return idx < APP_ART_VARIANT_COUNT ? idx : 0U;
}

inline constexpr const char* appArtVariantName(AppArtVariant variant) noexcept {
    switch (variant) {
    case AppArtVariant::Capsule:
        return "cover";
    case AppArtVariant::Hero:
        return "hero";
    case AppArtVariant::Logo:
        return "logo";
    case AppArtVariant::Icon:
        return "icon";
    }
    return "cover";
}

inline constexpr const char* appArtVariantAspect(AppArtVariant variant) noexcept {
    switch (variant) {
    case AppArtVariant::Capsule:
        return "2:3";
    case AppArtVariant::Hero:
        return "16:9";
    case AppArtVariant::Logo:
        return "wide";
    case AppArtVariant::Icon:
        return "1:1";
    }
    return "2:3";
}

// Deterministic aspect-safe artwork fallback order:
//   cover -> hero -> icon
//   hero  -> cover -> icon
//   icon  -> cover -> hero
//   logo  -> strict logo only (never substitutes opaque box cover)
inline std::array<AppArtVariant, 3> artFallbackOrder(AppArtVariant requested,
                                                     size_t& outCount) noexcept {
    switch (requested) {
    case AppArtVariant::Capsule:
        outCount = 3U;
        return {AppArtVariant::Capsule, AppArtVariant::Hero, AppArtVariant::Icon};
    case AppArtVariant::Hero:
        outCount = 3U;
        return {AppArtVariant::Hero, AppArtVariant::Capsule, AppArtVariant::Icon};
    case AppArtVariant::Icon:
        outCount = 3U;
        return {AppArtVariant::Icon, AppArtVariant::Capsule, AppArtVariant::Hero};
    case AppArtVariant::Logo:
        outCount = 1U;
        return {AppArtVariant::Logo, AppArtVariant::Logo, AppArtVariant::Logo};
    }
    outCount = 1U;
    return {AppArtVariant::Capsule, AppArtVariant::Capsule, AppArtVariant::Capsule};
}

inline AppArtVariant parseAppArtVariant(std::string_view text) noexcept {
    auto asciiLowerEq = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            const char ca =
                (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            if (ca != b[i]) return false;
        }
        return true;
    };
    if (asciiLowerEq(text, "hero") || asciiLowerEq(text, "banner") ||
        asciiLowerEq(text, "background")) {
        return AppArtVariant::Hero;
    }
    if (asciiLowerEq(text, "logo")) return AppArtVariant::Logo;
    if (asciiLowerEq(text, "icon")) return AppArtVariant::Icon;
    return AppArtVariant::Capsule;
}

// Local offline artwork payload returned by IAppsPort::appArt / LibraryIndexService.
struct AppArtFile {
    std::string contentType; // verified via magic bytes: image/jpeg | image/png | image/webp
    std::string etag;        // strong quoted ETag
    std::string bytes;       // raw image bytes
};

enum class ArtLookupStatus : uint8_t {
    Found,
    NotModified,
    NotFound,
};

struct ArtLookupResult {
    ArtLookupStatus status = ArtLookupStatus::NotFound;
    std::optional<AppArtFile> file;
    std::string etag;
    AppArtVariant resolvedVariant = AppArtVariant::Capsule;
    std::string aspect;
};

// Control calls only, one thread at a time (except lookupArt / catalogVersion /
// requestLibraryRefresh, which are thread-safe via LibraryIndexService).
class IAppsPort {
  public:
    virtual ~IAppsPort() = default;
    // Controls opt-in discovery of installed local games (Steam/Playnite/Heroic/Lutris/etc.).
    virtual void setDiscoverLocalGames(bool /*enabled*/) {}
    // What is installed now, in the order to show it. At most MAX_APPS are shown;
    // the desktop is one of them whether it is listed here or not.
    virtual std::vector<FoundApp> list() = 0;
    // Full discovered local game + launcher catalog without the MAX_APPS = 16 cap
    // (served by GET /api/screen/library). Defaults to list().
    virtual std::vector<FoundApp> library() { return list(); }
    // Local offline artwork for `id` (`variant`: "cover" | "capsule" | "hero" | "logo" | "icon").
    // Never performs network I/O; returns std::nullopt when absent.
    virtual std::optional<AppArtFile> appArt(const std::string& /*id*/,
                                             std::string_view /*variant*/) {
        return std::nullopt;
    }
    // Thread-safe conditional artwork lookup backed by LibraryIndexService (canonical-root
    // allowlist, 4 MiB cap, magic-byte Content-Type, 32 MiB LRU cache, 304 ETag check).
    // Safe to call concurrently from HttpClient threads without touching
    // ScreenService::onPortSince_.
    virtual ArtLookupResult lookupArt(const std::string& id, std::string_view variant,
                                      std::string_view ifNoneMatch = {},
                                      bool allowFallback = true) {
        const AppArtVariant requested = parseAppArtVariant(variant);
        size_t count = 1U;
        const std::array<AppArtVariant, 3> order = artFallbackOrder(requested, count);
        const size_t limit = allowFallback ? count : 1U;
        for (size_t i = 0; i < limit; ++i) {
            const AppArtVariant cand = order[i];
            auto file = appArt(id, appArtVariantName(cand));
            if ((!file || file->bytes.empty()) && cand == AppArtVariant::Capsule) {
                file = appArt(id, "capsule");
            }
            if (!file || file->bytes.empty()) continue;
            const std::string aspect = appArtVariantAspect(cand);
            if (!ifNoneMatch.empty() && !file->etag.empty() && ifNoneMatch == file->etag) {
                return {ArtLookupStatus::NotModified, std::nullopt, file->etag, cand, aspect};
            }
            std::string etag = file->etag;
            return {ArtLookupStatus::Found, std::move(file), std::move(etag), cand, aspect};
        }
        return {ArtLookupStatus::NotFound, std::nullopt, {}, requested, {}};
    }
    // Monotonic catalog version incremented whenever the background library snapshot changes.
    virtual uint64_t catalogVersion() const { return 0; }
    // Requests a debounced (or immediate) background rescan of local launcher metadata/art.
    virtual void requestLibraryRefresh(bool /*immediate*/ = false) {}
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
