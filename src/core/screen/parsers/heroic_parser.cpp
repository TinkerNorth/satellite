// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure offline Heroic Games Launcher metadata parsers (installed, store_cache,
// timestamps, and sideload library).
#include "core/screen/steam_vdf.h"

#include "core/json.h"
#include "core/screen/parsers/parser_common.h"

#include <algorithm>
#include <limits>

namespace satellite::screen {

using namespace parsers;

std::vector<DiscoveredLauncherGame> parseHeroicInstalledJson(std::string_view jsonText,
                                                             std::string_view runner) {
    std::vector<DiscoveredLauncherGame> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root)) return out;

    auto addEntry = [&](const std::string& key, const Json& obj) {
        if (!obj.is_object()) return;
        std::string appName = jsonStr(obj, "app_name");
        if (appName.empty()) appName = jsonStr(obj, "appName");
        if (appName.empty()) appName = key;
        std::string title = jsonStr(obj, "title");
        if (title.empty()) title = appName;
        if (appName.empty() || title.empty()) return;
        if (jsonBool(obj, "is_dlc", false)) return;

        DiscoveredLauncherGame g;
        g.id = "heroic:" + appName;
        g.source = "heroic";
        g.slug = appName;
        g.runner = runner.empty() ? jsonStr(obj, "runner") : std::string(runner);
        g.name = std::move(title);
        g.installDir = jsonStr(obj, "install_path");
        if (g.installDir.empty()) g.installDir = jsonStr(obj, "installPath");
        g.executable = jsonStr(obj, "executable");
        uint64_t sz = 0;
        if (jsonTryU64(obj, "install_size", sz) || jsonTryU64(obj, "installSize", sz)) {
            g.sizeOnDiskBytes = sz;
        }
        out.push_back(std::move(g));
    };

    if (root.is_object()) {
        if (root.contains("installed") && root["installed"].is_array()) {
            for (const Json& item : root["installed"]) addEntry("", item);
        } else {
            for (auto it = root.begin(); it != root.end(); ++it) addEntry(it.key(), it.value());
        }
    } else if (root.is_array()) {
        for (const Json& item : root) addEntry("", item);
    }
    return out;
}

std::unordered_map<std::string, HeroicLibraryMeta>
parseHeroicLibraryCacheJson(std::string_view jsonText, std::string_view runner) {
    std::unordered_map<std::string, HeroicLibraryMeta> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root)) return out;

    auto ingestItem = [&](const Json& obj) {
        if (!obj.is_object()) return;
        std::string appName = jsonStr(obj, "app_name");
        if (appName.empty()) appName = jsonStr(obj, "appName");
        if (appName.empty()) return;

        HeroicLibraryMeta meta;
        meta.appName = appName;
        meta.title = jsonStr(obj, "title");
        meta.runner = runner.empty() ? jsonStr(obj, "runner") : std::string(runner);

        const std::string coverUrl = jsonStr(obj, "art_cover");
        const std::string squareUrl = jsonStr(obj, "art_square");
        const std::string logoUrl = jsonStr(obj, "art_logo");
        const std::string bgUrl = jsonStr(obj, "art_background");
        if (!coverUrl.empty()) meta.coverCacheHash = heroicImageCacheFilename(coverUrl);
        if (!squareUrl.empty()) meta.squareCacheHash = heroicImageCacheFilename(squareUrl);
        if (!logoUrl.empty()) meta.logoCacheHash = heroicImageCacheFilename(logoUrl);
        if (!bgUrl.empty()) meta.backgroundCacheHash = heroicImageCacheFilename(bgUrl);

        if (const std::string rd = jsonStr(obj, "release_date"); !rd.empty()) {
            meta.releaseYear = extractLeadingYear(rd);
        } else if (const std::string rd2 = jsonStr(obj, "releaseDate"); !rd2.empty()) {
            meta.releaseYear = extractLeadingYear(rd2);
        }

        auto readGenres = [&](const Json& arr) {
            if (!arr.is_array()) return;
            for (const Json& g : arr) {
                if (g.is_string() && meta.genres.size() < 16U) {
                    const std::string s = g.get<std::string>();
                    if (!s.empty()) meta.genres.push_back(s);
                }
            }
        };
        if (obj.contains("genres")) readGenres(obj["genres"]);
        if (obj.contains("extra") && obj["extra"].is_object()) {
            const Json& extra = obj["extra"];
            if (extra.contains("genres")) readGenres(extra["genres"]);
            if (meta.releaseYear == 0U) {
                meta.releaseYear = extractLeadingYear(jsonStr(extra, "releaseDate"));
            }
            if (extra.contains("about") && extra["about"].is_object()) {
                if (extra["about"].contains("genres")) readGenres(extra["about"]["genres"]);
            }
        }
        out[appName] = std::move(meta);
    };

    if (root.is_array()) {
        for (const Json& item : root) ingestItem(item);
    } else if (root.is_object()) {
        if (root.contains("library") && root["library"].is_array()) {
            for (const Json& item : root["library"]) ingestItem(item);
        } else if (root.contains("games") && root["games"].is_array()) {
            for (const Json& item : root["games"]) ingestItem(item);
        }
    }
    return out;
}

std::unordered_map<std::string, HeroicTimestampEntry>
parseHeroicTimestampJson(std::string_view jsonText) {
    std::unordered_map<std::string, HeroicTimestampEntry> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root) || !root.is_object()) return out;

    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().is_object()) continue;
        const Json& obj = it.value();
        HeroicTimestampEntry entry;
        if (const auto fp = obj.find("firstPlayed"); fp != obj.end()) {
            if (fp->is_string()) {
                entry.firstPlayed = parseIso8601UtcEpochSeconds(fp->get<std::string>());
            } else if (fp->is_number_unsigned()) {
                const uint64_t v = fp->get<uint64_t>();
                entry.firstPlayed = (v > 100'000'000'000ULL) ? (v / 1000ULL) : v;
            }
        }
        if (const auto lp = obj.find("lastPlayed"); lp != obj.end()) {
            if (lp->is_string()) {
                entry.lastPlayed = parseIso8601UtcEpochSeconds(lp->get<std::string>());
            } else if (lp->is_number_unsigned()) {
                const uint64_t v = lp->get<uint64_t>();
                entry.lastPlayed = (v > 100'000'000'000ULL) ? (v / 1000ULL) : v;
            }
        }
        double total = 0.0;
        if (jsonTryNumber(obj, "totalPlayed", total) && total > 0.0) {
            entry.totalPlayedMinutes = static_cast<uint32_t>(
                std::min<double>(total, static_cast<double>(std::numeric_limits<uint32_t>::max())));
        }
        out[it.key()] = entry;
    }
    return out;
}

std::vector<DiscoveredLauncherGame> parseHeroicSideloadJson(std::string_view jsonText) {
    std::vector<DiscoveredLauncherGame> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root)) return out;

    const Json* games = nullptr;
    if (root.is_object() && root.contains("games") && root["games"].is_array()) {
        games = &root["games"];
    } else if (root.is_array()) {
        games = &root;
    }
    if (games == nullptr) return out;

    for (const Json& item : *games) {
        if (!item.is_object()) continue;
        const std::string appName = jsonStr(item, "app_name");
        std::string title = jsonStr(item, "title");
        if (title.empty()) title = appName;
        if (appName.empty() || title.empty()) continue;

        DiscoveredLauncherGame g;
        g.id = "heroic:" + appName;
        g.source = "heroic";
        g.slug = appName;
        g.runner = "sideload";
        g.name = std::move(title);
        g.installDir = jsonStr(item, "folder_name");
        if (item.contains("install") && item["install"].is_object()) {
            g.executable = jsonStr(item["install"], "executable");
        }
        g.artPath = sanitizeOfflineLocalPath(jsonStr(item, "art_square"));
        if (g.artPath.empty()) g.artPath = sanitizeOfflineLocalPath(jsonStr(item, "art_cover"));
        g.heroArtPath = sanitizeOfflineLocalPath(jsonStr(item, "art_cover"));
        out.push_back(std::move(g));
    }
    return out;
}

} // namespace satellite::screen
