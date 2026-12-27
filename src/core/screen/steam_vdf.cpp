// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/steam_vdf.h"

#include "core/json.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>

namespace satellite::screen {

namespace {

constexpr char asciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool eqCi(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

bool startsWithCi(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    text.remove_suffix(text.size() - prefix.size());
    return eqCi(text, prefix);
}

bool containsCi(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        std::string_view slice = haystack;
        slice.remove_prefix(i);
        slice.remove_suffix(slice.size() - needle.size());
        if (eqCi(slice, needle)) return true;
    }
    return false;
}

std::optional<uint64_t> parseU64(std::string_view s) noexcept {
    if (s.empty()) return std::nullopt;
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return val;
}

bool isAllDigits(std::string_view s) noexcept {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

struct VdfNode {
    std::string key;
    std::string value;
    bool isSection = false;
    std::vector<VdfNode> children;
};

struct VdfLexer {
    std::string_view src;
    size_t pos = 0;

    void skipWsAndComments() {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
                continue;
            }
            if (c == '/' && pos + 1U < src.size() && src[pos + 1U] == '/') {
                pos += 2U;
                while (pos < src.size() && src[pos] != '\n') ++pos;
                continue;
            }
            break;
        }
    }

    bool nextToken(std::string& out, bool& isBrace) {
        skipWsAndComments();
        isBrace = false;
        if (pos >= src.size()) return false;
        const char c = src[pos];
        if (c == '{' || c == '}') {
            out.assign(1U, c);
            ++pos;
            isBrace = true;
            return true;
        }
        if (c == '"') {
            ++pos;
            out.clear();
            while (pos < src.size() && src[pos] != '"') {
                if (src[pos] == '\\' && pos + 1U < src.size()) {
                    ++pos;
                    const char esc = src[pos++];
                    if (esc == 'n') {
                        out.push_back('\n');
                    } else if (esc == 't') {
                        out.push_back('\t');
                    } else {
                        out.push_back(esc);
                    }
                } else {
                    out.push_back(src[pos++]);
                }
            }
            if (pos < src.size() && src[pos] == '"') ++pos;
            return true;
        }
        out.clear();
        while (pos < src.size()) {
            const char ch = src[pos];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '{' || ch == '}' ||
                ch == '"') {
                break;
            }
            out.push_back(ch);
            ++pos;
        }
        return !out.empty();
    }
};

constexpr int MAX_VDF_DEPTH = 16;

void parseVdfBlock(VdfLexer& lex, std::vector<VdfNode>& out, int depth) {
    if (depth > MAX_VDF_DEPTH) return;
    std::string tok;
    bool isBrace = false;
    while (lex.nextToken(tok, isBrace)) {
        if (isBrace && tok == "}") return;
        if (isBrace) continue;
        VdfNode node;
        node.key = std::move(tok);
        std::string val;
        bool valBrace = false;
        if (!lex.nextToken(val, valBrace)) return;
        if (valBrace && val == "{") {
            node.isSection = true;
            parseVdfBlock(lex, node.children, depth + 1);
        } else if (valBrace && val == "}") {
            return;
        } else {
            node.value = std::move(val);
        }
        out.push_back(std::move(node));
    }
}

std::string unescapePath(std::string p) {
    // Strip trailing slashes (except root "/") so comparisons are consistent.
    while (p.size() > 1U && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    return p;
}

void pushUniquePath(std::vector<std::string>& out, const std::string& raw) {
    const std::string clean = unescapePath(raw);
    if (clean.empty()) return;
    if (std::find(out.begin(), out.end(), clean) == out.end()) out.push_back(clean);
}

} // namespace

std::vector<std::string> parseSteamLibraryFolders(std::string_view vdfText) {
    VdfLexer lex{vdfText, 0};
    std::vector<VdfNode> roots;
    parseVdfBlock(lex, roots, 0);

    std::vector<std::string> out;
    for (const VdfNode& root : roots) {
        if (!root.isSection) continue;
        if (!eqCi(root.key, "libraryfolders") && !eqCi(root.key, "LibraryFolders")) continue;
        for (const VdfNode& entry : root.children) {
            if (!isAllDigits(entry.key)) continue;
            if (!entry.isSection) {
                // Legacy format: "1" "/mnt/games/SteamLibrary"
                pushUniquePath(out, entry.value);
                continue;
            }
            for (const VdfNode& kv : entry.children) {
                if (!kv.isSection && eqCi(kv.key, "path")) {
                    pushUniquePath(out, kv.value);
                    break;
                }
            }
        }
    }
    return out;
}

std::optional<SteamAppManifest> parseSteamAppManifest(std::string_view acfText) {
    VdfLexer lex{acfText, 0};
    std::vector<VdfNode> roots;
    parseVdfBlock(lex, roots, 0);

    for (const VdfNode& root : roots) {
        if (!root.isSection || !eqCi(root.key, "AppState")) continue;
        SteamAppManifest m;
        for (const VdfNode& kv : root.children) {
            if (kv.isSection) continue;
            if (eqCi(kv.key, "appid")) {
                if (const auto v = parseU64(kv.value)) m.appId = *v;
            } else if (eqCi(kv.key, "name")) {
                m.name = kv.value;
            } else if (eqCi(kv.key, "installdir")) {
                m.installDir = kv.value;
            } else if (eqCi(kv.key, "StateFlags")) {
                if (const auto v = parseU64(kv.value)) m.stateFlags = static_cast<uint32_t>(*v);
            } else if (eqCi(kv.key, "LastPlayed")) {
                if (const auto v = parseU64(kv.value)) m.lastPlayed = *v;
            } else if (eqCi(kv.key, "SizeOnDisk")) {
                if (const auto v = parseU64(kv.value)) m.sizeOnDisk = *v;
            }
        }
        if (m.appId != 0U && !m.name.empty()) return m;
    }
    return std::nullopt;
}

bool isSteamToolOrRuntime(uint64_t appId, std::string_view name,
                          std::string_view installDir) noexcept {
    // Known Valve infrastructure, Proton, Steam Linux Runtime, and redistributable AppIDs.
    constexpr std::array<uint64_t, 12> RUNTIME_IDS = {
        228980ULL,  // Steamworks Common Redistributables
        250820ULL,  // SteamVR
        1070560ULL, // Steam Linux Runtime 1.0 (scout)
        1391110ULL, // Steam Linux Runtime 2.0 (soldier)
        1628350ULL, // Steam Linux Runtime 3.0 (sniper)
        1826330ULL, // Steam Linux Runtime 4.0
        1493710ULL, // Proton Experimental
        2180100ULL, // Proton Hotfix
        2805730ULL, // Proton 9.0
        2348590ULL, // Proton 8.0
        1887720ULL, // Proton 7.0
        1580130ULL, // Proton 6.3
    };
    if (std::find(RUNTIME_IDS.begin(), RUNTIME_IDS.end(), appId) != RUNTIME_IDS.end()) return true;
    if (startsWithCi(name, "Proton ") || eqCi(name, "Proton") ||
        startsWithCi(name, "Steam Linux Runtime") || startsWithCi(name, "Steamworks Common") ||
        eqCi(name, "SteamVR") || containsCi(name, "Dedicated Server") ||
        containsCi(name, " Soundtrack") || containsCi(name, " SDK") ||
        startsWithCi(installDir, "Proton ") || startsWithCi(installDir, "SteamLinuxRuntime")) {
        return true;
    }
    return false;
}

std::vector<std::string> steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant) {
    const std::string id = std::to_string(appId);
    if (eqCi(variant, "hero")) {
        return {
            id + "/library_hero.jpg", id + "_library_hero.jpg", id + "/library_hero.png",
            id + "_header.jpg",       id + "/header.jpg",
        };
    }
    if (eqCi(variant, "icon")) {
        return {
            id + "_icon.jpg", id + "/icon.jpg", id + "_icon.png",
            id + "_logo.png", id + "/logo.png",
        };
    }
    // Default: "capsule" (portrait grid tile preferred, header fallback).
    return {
        id + "/library_capsule.jpg",    id + "/library_600x900.jpg", id + "_library_600x900.jpg",
        id + "/library_capsule_2x.jpg", id + "/header.jpg",          id + "_header.jpg",
    };
}

std::optional<uint64_t> parseSteamAppIdString(std::string_view id) noexcept {
    constexpr std::string_view PREFIX = "steam:";
    if (!id.starts_with(PREFIX)) return std::nullopt;
    id.remove_prefix(PREFIX.size());
    const auto parsed = parseU64(id);
    if (!parsed || *parsed == 0U) return std::nullopt;
    return parsed;
}

std::optional<uint64_t> parseProcEnvironSteamAppId(std::string_view environBytes) noexcept {
    std::optional<uint64_t> fallbackGameId;
    while (!environBytes.empty()) {
        const size_t nul = environBytes.find('\0');
        std::string_view entry = environBytes;
        if (nul != std::string_view::npos) {
            entry.remove_suffix(entry.size() - nul);
            environBytes.remove_prefix(nul + 1U);
        } else {
            environBytes = {};
        }
        if (entry.starts_with("SteamAppId=")) {
            entry.remove_prefix(11U);
            if (const auto id = parseU64(entry); id && *id > 0U) return id;
        } else if (entry.starts_with("SteamGameId=")) {
            entry.remove_prefix(12U);
            if (const auto id = parseU64(entry); id && *id > 0U) fallbackGameId = id;
        }
    }
    return fallbackGameId;
}

std::vector<DiscoveredLauncherGame> parseHeroicInstalledJson(std::string_view jsonText) {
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
        g.name = std::move(title);
        g.installDir = jsonStr(obj, "install_path");
        g.executable = jsonStr(obj, "executable");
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
    g.installDir = jsonStr(obj, "InstallDirectory");
    g.artPath = jsonStr(obj, "CoverImage");
    return g;
}

std::vector<DiscoveredLauncherGame> parseLutrisGamesJson(std::string_view jsonText) {
    std::vector<DiscoveredLauncherGame> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root) || !root.is_array()) return out;
    for (const Json& item : root) {
        if (!item.is_object()) continue;
        if (item.contains("installed") && !jsonBool(item, "installed", true)) continue;
        std::string slug = jsonStr(item, "slug");
        if (slug.empty()) slug = jsonStr(item, "id");
        const std::string name = jsonStr(item, "name");
        if (slug.empty() || name.empty()) continue;
        DiscoveredLauncherGame g;
        g.id = "lutris:" + slug;
        g.source = "lutris";
        g.name = name;
        g.installDir = jsonStr(item, "directory");
        out.push_back(std::move(g));
    }
    return out;
}

} // namespace satellite::screen
