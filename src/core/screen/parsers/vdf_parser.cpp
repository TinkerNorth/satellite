// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure offline Steam text & binary VDF parsers, image magic-byte sniffer,
// URL/path security filter, and Steam art-path resolvers.
#include "core/screen/steam_vdf.h"

#include "core/byte_order.h"
#include "core/screen/parsers/parser_common.h"
#include "core/sha256.h"

#include <algorithm>
#include <array>
#include <limits>

namespace satellite::screen {

namespace {

using namespace parsers;

uint32_t crc32Ieee(std::string_view data) noexcept {
    uint32_t crc = 0xFFFFFFFFU;
    for (const char ch : data) {
        crc ^= static_cast<uint8_t>(ch);
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (crc & 1U) != 0U ? 0xFFFFFFFFU : 0U;
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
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

constexpr int MAX_VDF_DEPTH = 32;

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
    while (p.size() > 1U && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    return p;
}

void pushUniquePath(std::vector<std::string>& out, const std::string& raw) {
    const std::string clean = unescapePath(raw);
    if (clean.empty()) return;
    if (std::find(out.begin(), out.end(), clean) == out.end()) out.push_back(clean);
}

constexpr int MAX_BIN_VDF_DEPTH = 16;
constexpr size_t MAX_BIN_VDF_STRING_BYTES = 65536U;
constexpr size_t MAX_STEAM_SHORTCUTS = 4096U;

struct BinVdfReader {
    std::span<const uint8_t> data;
    size_t pos = 0;

    bool readByte(uint8_t& out) noexcept {
        if (pos >= data.size()) return false;
        out = data[pos++];
        return true;
    }

    bool readU32(uint32_t& out) noexcept {
        if (pos + 4U > data.size()) return false;
        out = readLE32(data.data() + pos);
        pos += 4U;
        return true;
    }

    bool skip(size_t n) noexcept {
        if (n > data.size() - pos) return false;
        pos += n;
        return true;
    }

    bool readCString(std::string& out) {
        out.clear();
        const size_t start = pos;
        while (pos < data.size()) {
            if (data[pos] == 0U) {
                const size_t len = pos - start;
                if (len > MAX_BIN_VDF_STRING_BYTES) return false;
                out.assign(reinterpret_cast<const char*>(data.data() + start), len);
                ++pos;
                return true;
            }
            if (pos - start >= MAX_BIN_VDF_STRING_BYTES) return false;
            ++pos;
        }
        return false;
    }

    bool skipWideString() noexcept {
        size_t chars = 0;
        while (pos + 2U <= data.size()) {
            const uint16_t ch = readLE16(data.data() + pos);
            pos += 2U;
            if (ch == 0U) return true;
            if (++chars > MAX_BIN_VDF_STRING_BYTES) return false;
        }
        return false;
    }
};

bool skipBinVdfMap(BinVdfReader& r, int depth);

bool skipBinVdfValue(BinVdfReader& r, uint8_t type, int depth) {
    std::string dummy;
    switch (type) {
    case 0x00U:
        return skipBinVdfMap(r, depth + 1);
    case 0x01U:
        return r.readCString(dummy);
    case 0x02U:
    case 0x03U:
    case 0x04U:
    case 0x06U:
        return r.skip(4U);
    case 0x05U:
        return r.skipWideString();
    case 0x07U:
        return r.skip(8U);
    default:
        return false;
    }
}

bool skipBinVdfMap(BinVdfReader& r, int depth) {
    if (depth > MAX_BIN_VDF_DEPTH) return false;
    while (true) {
        uint8_t type = 0;
        if (!r.readByte(type)) return false;
        if (type == 0x08U) return true;
        std::string key;
        if (!r.readCString(key)) return false;
        if (!skipBinVdfValue(r, type, depth)) return false;
    }
}

bool parseBinVdfTagsMap(BinVdfReader& r, std::vector<std::string>& tags, int depth) {
    if (depth > MAX_BIN_VDF_DEPTH) return false;
    while (true) {
        uint8_t type = 0;
        if (!r.readByte(type)) return false;
        if (type == 0x08U) return true;
        std::string key;
        if (!r.readCString(key)) return false;
        if (type == 0x01U) {
            std::string val;
            if (!r.readCString(val)) return false;
            if (!val.empty() && tags.size() < 64U) tags.push_back(std::move(val));
        } else {
            if (!skipBinVdfValue(r, type, depth)) return false;
        }
    }
}

bool parseBinVdfShortcutEntry(BinVdfReader& r, SteamShortcut& out, int depth) {
    if (depth > MAX_BIN_VDF_DEPTH) return false;
    while (true) {
        uint8_t type = 0;
        if (!r.readByte(type)) return false;
        if (type == 0x08U) return true;
        std::string key;
        if (!r.readCString(key)) return false;
        if (type == 0x01U) {
            std::string val;
            if (!r.readCString(val)) return false;
            if (eqCi(key, "AppName")) {
                out.appName = std::move(val);
            } else if (eqCi(key, "Exe")) {
                out.exe = std::move(val);
            } else if (eqCi(key, "StartDir")) {
                out.startDir = std::move(val);
            } else if (eqCi(key, "icon")) {
                out.icon = std::move(val);
            } else if (eqCi(key, "LaunchOptions")) {
                out.launchOptions = std::move(val);
            }
        } else if (type == 0x02U) {
            uint32_t v = 0;
            if (!r.readU32(v)) return false;
            if (eqCi(key, "appid")) {
                out.appId32 = v;
            } else if (eqCi(key, "LastPlayTime")) {
                out.lastPlayTime = v;
            }
        } else if (type == 0x00U && eqCi(key, "tags")) {
            if (!parseBinVdfTagsMap(r, out.tags, depth + 1)) return false;
        } else {
            if (!skipBinVdfValue(r, type, depth)) return false;
        }
    }
}

} // namespace

std::string_view sniffImageContentType(std::span<const uint8_t> bytes) noexcept {
    if (bytes.size() >= 3U && bytes[0] == 0xFFU && bytes[1] == 0xD8U && bytes[2] == 0xFFU) {
        return "image/jpeg";
    }
    if (bytes.size() >= 8U && bytes[0] == 0x89U && bytes[1] == 0x50U && bytes[2] == 0x4EU &&
        bytes[3] == 0x47U && bytes[4] == 0x0DU && bytes[5] == 0x0AU && bytes[6] == 0x1AU &&
        bytes[7] == 0x0AU) {
        return "image/png";
    }
    if (bytes.size() >= 12U && bytes[0] == 'R' && bytes[1] == 'I' && bytes[2] == 'F' &&
        bytes[3] == 'F' && bytes[8] == 'W' && bytes[9] == 'E' && bytes[10] == 'B' &&
        bytes[11] == 'P') {
        return "image/webp";
    }
    return {};
}

std::string_view sniffImageContentType(std::string_view bytes) noexcept {
    return sniffImageContentType(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
}

bool isRemoteUrl(std::string_view value) noexcept {
    const std::string_view t = trimSv(value);
    if (t.empty()) return false;
    if (t.size() >= 2U && ((t[0] == '\\' && t[1] == '\\') || (t[0] == '/' && t[1] == '/'))) {
        return true;
    }
    if (startsWithCi(t, "data:") || startsWithCi(t, "file:")) return true;
    const auto isAsciiAlpha = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    const auto isSchemeChar = [&](char c) noexcept {
        return isAsciiAlpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
    };
    if (isAsciiAlpha(t[0])) {
        size_t i = 1U;
        while (i < t.size() && isSchemeChar(t[i])) ++i;
        if (i + 2U < t.size() && t[i] == ':' && t[i + 1U] == '/' && t[i + 2U] == '/') {
            return true;
        }
    }
    return false;
}

std::string sha256HexLower(std::string_view input) { return satellite::sha256HexLower(input); }

std::string heroicImageCacheFilename(std::string_view url) {
    const std::string_view trimmed = trimSv(url);
    if (trimmed.empty()) return {};
    return satellite::sha256HexLower(trimmed);
}

std::vector<std::string> parseSteamLibraryFolders(std::string_view vdfText) {
    VdfLexer lex{vdfText, 0};
    std::vector<VdfNode> roots;
    parseVdfBlock(lex, roots, 0);

    std::vector<std::string> out;
    for (const VdfNode& root : roots) {
        if (!root.isSection || !eqCi(root.key, "libraryfolders")) continue;
        for (const VdfNode& entry : root.children) {
            if (!isAllDigits(entry.key)) continue;
            if (!entry.isSection) {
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

std::unordered_map<uint64_t, SteamLocalConfigEntry>
parseSteamLocalConfigVdf(std::string_view vdfText) {
    std::unordered_map<uint64_t, SteamLocalConfigEntry> out;
    VdfLexer lex{vdfText, 0};

    std::vector<std::string> path;
    path.reserve(16U);

    auto inSteamAppsEntry = [&path]() -> std::optional<uint64_t> {
        if (path.size() < 2U) return std::nullopt;
        const size_t n = path.size();
        if (!eqCi(path[n - 2U], "apps")) return std::nullopt;
        if (n >= 5U && eqCi(path[n - 3U], "Steam") && eqCi(path[n - 4U], "Valve") &&
            eqCi(path[n - 5U], "Software")) {
            return parseU64(path[n - 1U]);
        }
        return std::nullopt;
    };

    std::string tok;
    bool isBrace = false;
    while (lex.nextToken(tok, isBrace)) {
        if (isBrace) {
            if (tok == "}" && !path.empty()) path.pop_back();
            continue;
        }
        std::string val;
        bool valBrace = false;
        if (!lex.nextToken(val, valBrace)) break;
        if (valBrace && val == "{") {
            if (path.size() < static_cast<size_t>(MAX_VDF_DEPTH)) {
                path.push_back(std::move(tok));
            } else {
                int skipDepth = 1;
                while (skipDepth > 0 && lex.nextToken(val, valBrace)) {
                    if (valBrace && val == "{") {
                        ++skipDepth;
                    } else if (valBrace && val == "}") {
                        --skipDepth;
                    }
                }
            }
        } else if (valBrace && val == "}") {
            if (!path.empty()) path.pop_back();
        } else {
            if (const auto appId = inSteamAppsEntry(); appId && *appId > 0U) {
                auto& entry = out[*appId];
                entry.appId = *appId;
                if (eqCi(tok, "Playtime")) {
                    if (const auto v = parseU64(val)) {
                        entry.playtimeMinutes = static_cast<uint32_t>(
                            std::min<uint64_t>(*v, std::numeric_limits<uint32_t>::max()));
                    }
                } else if (eqCi(tok, "Playtime2wks")) {
                    if (const auto v = parseU64(val)) {
                        entry.playtime2wksMinutes = static_cast<uint32_t>(
                            std::min<uint64_t>(*v, std::numeric_limits<uint32_t>::max()));
                    }
                } else if (eqCi(tok, "LastPlayed")) {
                    if (const auto v = parseU64(val)) entry.lastPlayed = *v;
                } else if (eqCi(tok, "LaunchOptions")) {
                    entry.launchOptions = std::move(val);
                }
            }
        }
    }
    return out;
}

uint64_t computeSteamShortcutId64(uint32_t appId32) noexcept {
    return (static_cast<uint64_t>(appId32) << 32ULL) | 0x02000000ULL;
}

uint32_t computeSteamShortcutLegacyAppId32(std::string_view exe, std::string_view appName) {
    std::string combined;
    combined.reserve(exe.size() + appName.size());
    combined.append(exe);
    combined.append(appName);
    return crc32Ieee(combined) | 0x80000000U;
}

std::vector<SteamShortcut> parseSteamShortcutsVdf(std::span<const uint8_t> bytes) {
    std::vector<SteamShortcut> out;
    if (bytes.size() < 4U) return out;
    BinVdfReader r{bytes, 0};

    while (r.pos < r.data.size()) {
        uint8_t rootType = 0;
        if (!r.readByte(rootType)) break;
        if (rootType == 0x08U) break;
        std::string rootKey;
        if (!r.readCString(rootKey)) break;
        if (rootType == 0x00U && eqCi(rootKey, "shortcuts")) {
            while (r.pos < r.data.size() && out.size() < MAX_STEAM_SHORTCUTS) {
                uint8_t entryType = 0;
                if (!r.readByte(entryType)) return out;
                if (entryType == 0x08U) break;
                std::string idxKey;
                if (!r.readCString(idxKey)) return out;
                if (entryType != 0x00U) {
                    if (!skipBinVdfValue(r, entryType, 2)) return out;
                    continue;
                }
                SteamShortcut sc;
                if (!parseBinVdfShortcutEntry(r, sc, 2)) return out;
                if (sc.appName.empty()) continue;
                if (sc.appId32 == 0U) {
                    sc.appId32 = computeSteamShortcutLegacyAppId32(sc.exe, sc.appName);
                }
                sc.launchAppId64 = computeSteamShortcutId64(sc.appId32);
                out.push_back(std::move(sc));
            }
        } else {
            if (!skipBinVdfValue(r, rootType, 1)) break;
        }
    }
    return out;
}

std::vector<SteamShortcut> parseSteamShortcutsVdf(std::string_view bytes) {
    return parseSteamShortcutsVdf(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
}

bool isSteamToolOrRuntime(uint64_t appId, std::string_view name,
                          std::string_view installDir) noexcept {
    constexpr std::array<uint64_t, 12> RUNTIME_IDS = {
        228980ULL,  250820ULL,  1070560ULL, 1391110ULL, 1628350ULL, 1826330ULL,
        1493710ULL, 2180100ULL, 2805730ULL, 2348590ULL, 1887720ULL, 1580130ULL,
    };
    if (std::find(RUNTIME_IDS.begin(), RUNTIME_IDS.end(), appId) != RUNTIME_IDS.end()) return true;
    return startsWithCi(name, "Proton ") || eqCi(name, "Proton") ||
           startsWithCi(name, "Steam Linux Runtime") || startsWithCi(name, "Steamworks Common") ||
           eqCi(name, "SteamVR") || containsCi(name, "Dedicated Server") ||
           containsCi(name, " Soundtrack") || containsCi(name, " SDK") ||
           startsWithCi(installDir, "Proton ") || startsWithCi(installDir, "SteamLinuxRuntime");
}

bool isSteamHashedCacheSubdirName(std::string_view dirName) noexcept {
    return dirName.size() == 40U && std::all_of(dirName.begin(), dirName.end(), isAsciiHex);
}

std::vector<std::string> steamCustomGridCandidateNames(uint64_t appIdOrU32,
                                                       std::string_view variant) {
    const std::string id = std::to_string(appIdOrU32);
    if (eqCi(variant, "hero")) { return {id + "_hero.png", id + "_hero.jpg", id + "_hero.webp"}; }
    if (eqCi(variant, "logo")) { return {id + "_logo.png", id + "_logo.jpg", id + "_logo.webp"}; }
    if (eqCi(variant, "icon")) { return {id + "_icon.png", id + "_icon.jpg", id + "_icon.webp"}; }
    return {id + "p.png", id + "p.jpg", id + "p.webp", id + ".png", id + ".jpg", id + ".webp"};
}

std::vector<std::string> steamHashedCacheFileNames(std::string_view variant) {
    if (eqCi(variant, "hero")) {
        return {
            "library_hero_2x.jpg", "library_hero.jpg", "library_hero_2x.png",
            "library_hero.png",    "header.jpg",       "header.png",
        };
    }
    if (eqCi(variant, "logo")) { return {"logo_2x.png", "logo.png", "logo.jpg"}; }
    if (eqCi(variant, "icon")) { return {"icon.png", "icon.jpg", "logo.png"}; }
    return {
        "library_capsule_2x.jpg",
        "library_capsule.jpg",
        "library_600x900_2x.jpg",
        "library_600x900.jpg",
        "library_capsule.png",
        "library_600x900.png",
        "header.jpg",
        "header.png",
    };
}

std::vector<std::string> steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant) {
    const std::string id = std::to_string(appId);
    if (eqCi(variant, "hero")) {
        return {
            id + "/library_hero_2x.jpg", id + "/library_hero.jpg", id + "_library_hero.jpg",
            id + "/library_hero.png",    id + "_library_hero.png", id + "/header.jpg",
            id + "_header.jpg",
        };
    }
    if (eqCi(variant, "logo")) {
        return {
            id + "/logo_2x.png", id + "/logo.png", id + "_logo.png",
            id + "/logo.jpg",    id + "_logo.jpg",
        };
    }
    if (eqCi(variant, "icon")) {
        return {
            id + "_icon.jpg", id + "/icon.jpg", id + "_icon.png",
            id + "/icon.png", id + "_logo.png", id + "/logo.png",
        };
    }
    return {
        id + "/library_capsule_2x.jpg", id + "/library_capsule.jpg", id + "/library_600x900_2x.jpg",
        id + "/library_600x900.jpg",    id + "_library_600x900.jpg", id + "/library_capsule.png",
        id + "/library_600x900.png",    id + "/header.jpg",          id + "_header.jpg",
    };
}

std::vector<std::string>
steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant,
                               const std::vector<std::string>& hashedSubdirs) {
    std::vector<std::string> out;
    const std::string id = std::to_string(appId);
    const auto hashedFiles = steamHashedCacheFileNames(variant);
    for (const std::string& sub : hashedSubdirs) {
        if (!isSteamHashedCacheSubdirName(sub)) continue;
        for (const std::string& fname : hashedFiles) {
            std::string rel;
            rel.reserve(id.size() + 1U + sub.size() + 1U + fname.size());
            rel.append(id);
            rel.push_back('/');
            rel.append(sub);
            rel.push_back('/');
            rel.append(fname);
            out.push_back(std::move(rel));
        }
    }
    auto legacy = steamArtCandidateRelativePaths(appId, variant);
    out.insert(out.end(), std::make_move_iterator(legacy.begin()),
               std::make_move_iterator(legacy.end()));
    return out;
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

} // namespace satellite::screen
