// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure offline Playnite 9/10 LiteDB v5 and Playnite 8 JSON library parsers.
#include "core/screen/steam_vdf.h"

#include "core/json.h"
#include "core/screen/parsers/litedb_bson_parser.h"
#include "core/screen/parsers/parser_common.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace satellite::screen {

using namespace parsers;

std::optional<std::string> parsePlayniteConfigDatabasePath(std::string_view configJsonText) {
    Json root;
    if (!jsonParse(std::string(configJsonText), root) || !root.is_object()) return std::nullopt;
    std::string dbPath = jsonStr(root, "DatabasePath");
    if (dbPath.empty() || isRemoteUrl(dbPath)) return std::nullopt;
    return dbPath;
}

std::vector<PlayniteGameRecord> parsePlayniteLiteDbGames(std::span<const uint8_t> dbBytes) {
    std::vector<PlayniteGameRecord> out;
    std::set<std::string> seenGuids;

    forEachLiteDbBsonDocument(dbBytes, [&](std::span<const uint8_t> doc) {
        PlayniteGameRecord rec;
        bool sawGuidId = false;
        bool isSystemColDoc = false;

        const bool ok = walkBsonDocument(doc, 0, [&](const BsonField& f) {
            if (f.key == "_id") {
                const std::string g = bsonFieldToGuid(f);
                if (!g.empty()) {
                    rec.guid = g;
                    sawGuidId = true;
                } else if (f.type == 0x02U && !f.strVal.empty() && f.strVal[0] == '$') {
                    isSystemColDoc = true;
                }
            } else if (f.key == "indexes" && f.type == 0x03U) {
                isSystemColDoc = true;
            } else if (f.key == "Name" && f.type == 0x02U) {
                rec.name = std::string(f.strVal);
            } else if (f.key == "SortingName" && f.type == 0x02U) {
                rec.sortTitle = std::string(f.strVal);
            } else if (f.key == "IsInstalled" && f.type == 0x08U) {
                rec.installed = f.boolVal;
            } else if (f.key == "Hidden" && f.type == 0x08U) {
                rec.hidden = f.boolVal;
            } else if (f.key == "Favorite" && f.type == 0x08U) {
                rec.favorite = f.boolVal;
            } else if (f.key == "InstallDirectory" && f.type == 0x02U) {
                rec.installDir = std::string(f.strVal);
            } else if (f.key == "Playtime") {
                uint64_t secs = 0;
                if ((f.type == 0x10U || f.type == 0x12U) && f.intVal > 0) {
                    secs = static_cast<uint64_t>(f.intVal);
                } else if (f.type == 0x01U && std::isfinite(f.doubleVal) && f.doubleVal > 0.0) {
                    constexpr double MAX_SECS =
                        static_cast<double>(std::numeric_limits<uint32_t>::max()) * 60.0;
                    secs = static_cast<uint64_t>(std::min(f.doubleVal, MAX_SECS));
                }
                rec.playtimeMinutes = static_cast<uint32_t>(
                    std::min<uint64_t>(secs / 60ULL, std::numeric_limits<uint32_t>::max()));
            } else if (f.key == "LastActivity") {
                if (f.type == 0x09U && f.intVal > 0) {
                    rec.lastPlayed = static_cast<uint64_t>(f.intVal) / 1000ULL;
                } else if ((f.type == 0x10U || f.type == 0x12U) && f.intVal > 0) {
                    const auto v = static_cast<uint64_t>(f.intVal);
                    rec.lastPlayed = (v > 100'000'000'000ULL) ? (v / 1000ULL) : v;
                } else if (f.type == 0x02U) {
                    rec.lastPlayed = parseIso8601UtcEpochSeconds(f.strVal);
                }
            } else if (f.key == "ReleaseYear" && (f.type == 0x10U || f.type == 0x12U)) {
                if (f.intVal >= 1970 && f.intVal <= 2100) {
                    rec.releaseYear = static_cast<uint16_t>(f.intVal);
                }
            } else if (f.key == "ReleaseDate" && rec.releaseYear == 0U) {
                if (f.type == 0x09U) {
                    rec.releaseYear = utcYearFromEpochSeconds(f.intVal / 1000LL);
                } else if (f.type == 0x03U) {
                    (void)walkBsonDocument(f.raw, 1, [&](const BsonField& sub) {
                        if (sub.key == "ReleaseDate" && sub.type == 0x09U) {
                            rec.releaseYear = utcYearFromEpochSeconds(sub.intVal / 1000LL);
                        } else if (sub.key == "ReleaseDate" && sub.type == 0x02U) {
                            rec.releaseYear = extractLeadingYear(sub.strVal);
                        }
                    });
                } else if (f.type == 0x02U) {
                    rec.releaseYear = extractLeadingYear(f.strVal);
                }
            } else if (f.key == "SourceId") {
                const std::string g = bsonFieldToGuid(f);
                if (!g.empty()) rec.sourceId = g;
            } else if (f.key == "GenreIds" && f.type == 0x04U) {
                (void)walkBsonDocument(f.raw, 1, [&](const BsonField& elem) {
                    const std::string g = bsonFieldToGuid(elem);
                    if (!g.empty() && rec.genreIds.size() < 32U) rec.genreIds.push_back(g);
                });
            } else if (f.key == "PlatformIds" && f.type == 0x04U) {
                (void)walkBsonDocument(f.raw, 1, [&](const BsonField& elem) {
                    const std::string g = bsonFieldToGuid(elem);
                    if (!g.empty() && rec.platformIds.size() < 16U) rec.platformIds.push_back(g);
                });
            } else if (f.key == "CoverImage" && f.type == 0x02U) {
                rec.coverImage = sanitizeOfflineLocalPath(f.strVal);
            } else if (f.key == "BackgroundImage" && f.type == 0x02U) {
                rec.backgroundImage = sanitizeOfflineLocalPath(f.strVal);
            } else if (f.key == "Icon" && f.type == 0x02U) {
                rec.iconImage = sanitizeOfflineLocalPath(f.strVal);
            }
        });

        if (ok && sawGuidId && !isSystemColDoc && !rec.name.empty() &&
            seenGuids.insert(rec.guid).second) {
            out.push_back(std::move(rec));
        }
    });
    return out;
}

std::unordered_map<std::string, std::string>
parsePlayniteLiteDbNamedRefs(std::span<const uint8_t> dbBytes) {
    std::unordered_map<std::string, std::string> out;
    forEachLiteDbBsonDocument(dbBytes, [&](std::span<const uint8_t> doc) {
        std::string guid;
        std::string name;
        bool isSystemColDoc = false;
        const bool ok = walkBsonDocument(doc, 0, [&](const BsonField& f) {
            if (f.key == "_id") {
                guid = bsonFieldToGuid(f);
                if (f.type == 0x02U && !f.strVal.empty() && f.strVal[0] == '$') {
                    isSystemColDoc = true;
                }
            } else if (f.key == "indexes" && f.type == 0x03U) {
                isSystemColDoc = true;
            } else if (f.key == "Name" && f.type == 0x02U) {
                name = std::string(f.strVal);
            }
        });
        if (ok && !isSystemColDoc && !guid.empty() && !name.empty()) {
            out.emplace(std::move(guid), std::move(name));
        }
    });
    return out;
}

std::optional<DiscoveredLauncherGame> parsePlayniteGameJson(std::string_view jsonText) {
    Json obj;
    if (!jsonParse(std::string(jsonText), obj) || !obj.is_object()) return std::nullopt;
    if (!jsonBool(obj, "IsInstalled", false) || jsonBool(obj, "Hidden", false)) return std::nullopt;
    const std::string id = jsonStr(obj, "Id");
    const std::string name = jsonStr(obj, "Name");
    if (id.empty() || name.empty()) return std::nullopt;

    DiscoveredLauncherGame g;
    g.id = "playnite:" + id;
    g.source = "playnite";
    g.name = name;
    g.sortTitle = jsonStr(obj, "SortingName");
    g.installDir = jsonStr(obj, "InstallDirectory");
    g.artPath = sanitizeOfflineLocalPath(jsonStr(obj, "CoverImage"));
    g.heroArtPath = sanitizeOfflineLocalPath(jsonStr(obj, "BackgroundImage"));
    g.iconArtPath = sanitizeOfflineLocalPath(jsonStr(obj, "Icon"));
    g.favorite = jsonBool(obj, "Favorite", false);
    g.installed = true;
    g.hidden = false;
    uint64_t playtimeSec = 0;
    if (jsonTryU64(obj, "Playtime", playtimeSec)) {
        g.playtimeMinutes = static_cast<uint32_t>(
            std::min<uint64_t>(playtimeSec / 60ULL, std::numeric_limits<uint32_t>::max()));
    }
    const std::string lastAct = jsonStr(obj, "LastActivity");
    if (!lastAct.empty()) g.lastPlayed = parseIso8601UtcEpochSeconds(lastAct);
    long year = 0;
    if (jsonTryInt(obj, "ReleaseYear", year) && year >= 1970 && year <= 2100) {
        g.releaseYear = static_cast<uint16_t>(year);
    }
    return g;
}

} // namespace satellite::screen
