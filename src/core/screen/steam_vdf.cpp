// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/steam_vdf.h"

#include "core/byte_order.h"
#include "core/hex.h"
#include "core/json.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>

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

std::string_view trimSv(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1U);
    }
    return s;
}

std::optional<uint64_t> parseU64(std::string_view s) noexcept {
    s = trimSv(s);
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

bool isAsciiHex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Pure Howard Hinnant civil-calendar math (zero <ctime>/gmtime dependencies).
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2U) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned shiftedM = m > 2U ? (m - 3U) : (m + 9U);
    const unsigned doy = (153U * shiftedM + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

uint16_t utcYearFromEpochSeconds(int64_t epochSec) noexcept {
    // Floor-divide by 86400 seconds/day.
    int64_t z = epochSec >= 0 ? (epochSec / 86400) : ((epochSec - 86399) / 86400);
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const unsigned mp = (5U * doy + 2U) / 153U;
    const unsigned m = mp < 10U ? (mp + 3U) : (mp - 9U);
    y += (m <= 2U) ? 1 : 0;
    if (y < 1970 || y > 2100) return 0;
    return static_cast<uint16_t>(y);
}

uint16_t extractLeadingYear(std::string_view text) {
    text = trimSv(text);
    if (text.size() < 4U) return 0;
    uint64_t year = 0;
    const auto parsed = parseU64(text.substr(0, 4U));
    if (!parsed) return 0;
    year = *parsed;
    if (year < 1970U || year > 2100U) return 0;
    return static_cast<uint16_t>(year);
}

uint64_t parseIso8601UtcEpochSeconds(std::string_view text) {
    text = trimSv(text);
    if (text.empty()) return 0;
    if (const auto rawNum = parseU64(text)) {
        // Distinguish milliseconds vs seconds cleanly.
        return (*rawNum > 100'000'000'000ULL) ? (*rawNum / 1000ULL) : *rawNum;
    }
    // Expected prefix: YYYY-MM-DD (optionally followed by T/space HH:MM:SS).
    if (text.size() < 10U || text[4] != '-' || text[7] != '-') return 0;
    const auto year = parseU64(text.substr(0, 4U));
    const auto month = parseU64(text.substr(5U, 2U));
    const auto day = parseU64(text.substr(8U, 2U));
    if (!year || !month || !day || *year < 1970U || *year > 2100U || *month < 1U || *month > 12U ||
        *day < 1U || *day > 31U) {
        return 0;
    }
    uint64_t hour = 0;
    uint64_t minute = 0;
    uint64_t second = 0;
    if (text.size() >= 19U && (text[10] == 'T' || text[10] == 't' || text[10] == ' ') &&
        text[13] == ':' && text[16] == ':') {
        const auto h = parseU64(text.substr(11U, 2U));
        const auto m = parseU64(text.substr(14U, 2U));
        const auto s = parseU64(text.substr(17U, 2U));
        if (h && m && s && *h < 24U && *m < 60U && *s <= 60U) {
            hour = *h;
            minute = *m;
            second = *s;
        }
    }
    const int64_t days = daysFromCivil(static_cast<int64_t>(*year), static_cast<unsigned>(*month),
                                       static_cast<unsigned>(*day));
    if (days < 0) return 0;
    return static_cast<uint64_t>(days) * 86400ULL + hour * 3600ULL + minute * 60ULL + second;
}

bool hasPathTraversalToken(std::string_view path) {
    size_t pos = 0;
    while (pos <= path.size()) {
        size_t sep = path.find_first_of("/\\", pos);
        const std::string_view part =
            (sep == std::string_view::npos) ? path.substr(pos) : path.substr(pos, sep - pos);
        if (part == "..") return true;
        if (sep == std::string_view::npos) break;
        pos = sep + 1U;
    }
    return false;
}

std::string sanitizeOfflineLocalPath(std::string_view raw) {
    const std::string_view trimmed = trimSv(raw);
    if (trimmed.empty() || isRemoteUrl(trimmed) || hasPathTraversalToken(trimmed)) return {};
    return std::string(trimmed);
}

// ---- Pure SHA-256 (FIPS 180-4) ----------------------------------------------

constexpr uint32_t rotr32(uint32_t x, uint32_t n) noexcept { return (x >> n) | (x << (32U - n)); }

constexpr std::array<uint32_t, 64> SHA256_K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U,
};

void sha256Compress(std::array<uint32_t, 8>& state, const uint8_t block[64]) noexcept {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16U; ++i) { w[i] = readBE32(block + i * 4U); }
    for (size_t i = 16U; i < 64U; ++i) {
        const uint32_t s0 = rotr32(w[i - 15U], 7U) ^ rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
        const uint32_t s1 = rotr32(w[i - 2U], 17U) ^ rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }
    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];
    for (size_t i = 0; i < 64U; ++i) {
        const uint32_t s1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + s1 + ch + SHA256_K[i] + w[i];
        const uint32_t s0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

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

// ---- Valve Text KeyValues Lexer ---------------------------------------------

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

// ---- Valve Binary VDF (shortcuts.vdf) Helpers -------------------------------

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

// ---- LiteDB v5 + Pure BSON Parser (Playnite 9/10) ---------------------------

constexpr size_t LITEDB_V5_PAGE_SIZE = 8192U;
constexpr size_t LITEDB_PAGE_HEADER_SIZE = 32U;
constexpr size_t LITEDB_DATA_BLOCK_HEADER = 6U;
constexpr uint8_t LITEDB_PAGE_TYPE_DATA = 4U;
constexpr uint32_t LITEDB_EMPTY_PAGE_ID = 0xFFFFFFFFU;
constexpr std::string_view LITEDB_HEADER_MAGIC = "** This is a LiteDB file **";
constexpr size_t LITEDB_MAX_CHAIN_HOPS = 64U;
constexpr size_t LITEDB_MAX_DOC_BYTES = size_t{2} * 1024U * 1024U;
constexpr size_t LITEDB_MAX_TOTAL_DOCS = 32768U;
constexpr size_t LITEDB_MAX_TOTAL_ASSEMBLED_BYTES = size_t{64} * 1024U * 1024U;
constexpr int MAX_BSON_DEPTH = 12;

int64_t readLE64s(const uint8_t* p) noexcept {
    const uint64_t lo = readLE32(p);
    const uint64_t hi = readLE32(p + 4U);
    return static_cast<int64_t>((hi << 32U) | lo);
}

std::string formatGuidUuid(const uint8_t bytes[16], uint8_t subtype) {
    // Subtype 0x03 (.NET Guid.ToByteArray): first 3 fields little-endian, tail big-endian.
    // Subtype 0x04 (RFC 4122 UUID): all big-endian.
    std::array<uint8_t, 16> ordered{};
    if (subtype == 0x03U) {
        ordered[0] = bytes[3];
        ordered[1] = bytes[2];
        ordered[2] = bytes[1];
        ordered[3] = bytes[0];
        ordered[4] = bytes[5];
        ordered[5] = bytes[4];
        ordered[6] = bytes[7];
        ordered[7] = bytes[6];
        for (size_t i = 8U; i < 16U; ++i) ordered[i] = bytes[i];
    } else {
        std::memcpy(ordered.data(), bytes, 16U);
    }
    std::string out;
    out.reserve(36U);
    for (size_t i = 0; i < 16U; ++i) {
        if (i == 4U || i == 6U || i == 8U || i == 10U) out.push_back('-');
        appendHexByte(out, ordered[i]);
    }
    return out;
}

bool isValidLiteDbV5Header(std::span<const uint8_t> dbBytes) noexcept {
    if (dbBytes.size() < LITEDB_V5_PAGE_SIZE) return false;
    const std::string_view magic(reinterpret_cast<const char*>(dbBytes.data() + 32U),
                                 LITEDB_HEADER_MAGIC.size());
    if (magic != LITEDB_HEADER_MAGIC) return false;
    // FileVersion byte at offset 59 is 8 for LiteDB v5.
    const uint8_t fileVersion = dbBytes[59U];
    return fileVersion == 8U;
}

bool readLiteDbSlot(std::span<const uint8_t> dbBytes, uint32_t pageId, uint8_t slotIdx,
                    std::span<const uint8_t>& outBlock, uint16_t& outSlotPos) noexcept {
    const size_t pageCount = dbBytes.size() / LITEDB_V5_PAGE_SIZE;
    if (pageId >= pageCount) return false;
    const size_t pageStart = static_cast<size_t>(pageId) * LITEDB_V5_PAGE_SIZE;
    const uint8_t* const page = dbBytes.data() + pageStart;
    if (page[4U] != LITEDB_PAGE_TYPE_DATA) return false;
    // Since slotIdx is uint8_t (0..255), footerRel is in [7168..8188], always >= header size.
    const size_t footerRel = LITEDB_V5_PAGE_SIZE - (static_cast<size_t>(slotIdx) + 1U) * 4U;
    static_assert(LITEDB_V5_PAGE_SIZE - (size_t{256U} * 4U) >= LITEDB_PAGE_HEADER_SIZE);
    const uint16_t slotLen = readLE16(page + footerRel);
    const uint16_t slotPos = readLE16(page + footerRel + 2U);
    if (slotLen < LITEDB_DATA_BLOCK_HEADER || slotPos < LITEDB_PAGE_HEADER_SIZE) return false;
    if (static_cast<size_t>(slotPos) + static_cast<size_t>(slotLen) > footerRel) return false;
    outBlock = std::span<const uint8_t>(page + slotPos, slotLen);
    outSlotPos = slotPos;
    return true;
}

template <typename Callback>
void forEachLiteDbBsonDocument(std::span<const uint8_t> dbBytes, Callback&& onDoc) {
    if (!isValidLiteDbV5Header(dbBytes)) return;
    const size_t pageCount = dbBytes.size() / LITEDB_V5_PAGE_SIZE;
    std::vector<uint8_t> assembled;
    std::set<std::pair<uint32_t, uint16_t>> seenHeads;
    size_t totalDocs = 0U;
    size_t totalAssembledBytes = 0U;

    for (size_t pageId = 1U; pageId < pageCount; ++pageId) {
        const size_t pageStart = pageId * LITEDB_V5_PAGE_SIZE;
        const uint8_t* const page = dbBytes.data() + pageStart;
        if (page[4U] != LITEDB_PAGE_TYPE_DATA) continue;
        const uint8_t highestIndex = page[30U];
        if (highestIndex == 0xFFU) continue;

        for (unsigned slot = 0U; slot <= static_cast<unsigned>(highestIndex); ++slot) {
            if (totalDocs >= LITEDB_MAX_TOTAL_DOCS ||
                totalAssembledBytes >= LITEDB_MAX_TOTAL_ASSEMBLED_BYTES) {
                return;
            }
            std::span<const uint8_t> head;
            uint16_t headPos = 0U;
            if (!readLiteDbSlot(dbBytes, static_cast<uint32_t>(pageId), static_cast<uint8_t>(slot),
                                head, headPos)) {
                continue;
            }
            // Only assemble starting from non-extend head blocks (Extend == 0).
            if (head[0] != 0U) continue;
            // Deduplicate aliased footer slots pointing at the same (pageId, byteOffset) head
            // to prevent 255x per-page chain-walk CPU amplification on hostile databases.
            if (!seenHeads.insert({static_cast<uint32_t>(pageId), headPos}).second) continue;

            uint32_t nextPage = readLE32(head.data() + 1U);
            uint8_t nextSlot = head[5U];

            if (nextPage == LITEDB_EMPTY_PAGE_ID) {
                const auto payload = head.subspan(LITEDB_DATA_BLOCK_HEADER);
                if (payload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                    return;
                }
                totalAssembledBytes += payload.size();
                ++totalDocs;
                onDoc(payload);
                continue;
            }

            assembled.clear();
            const auto firstPayload = head.subspan(LITEDB_DATA_BLOCK_HEADER);
            if (firstPayload.size() > LITEDB_MAX_DOC_BYTES ||
                firstPayload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                return;
            }
            assembled.insert(assembled.end(), firstPayload.begin(), firstPayload.end());
            totalAssembledBytes += firstPayload.size();

            std::set<std::pair<uint32_t, uint16_t>> visited;
            visited.insert({static_cast<uint32_t>(pageId), headPos});
            bool chainOk = true;
            for (size_t hop = 0; hop < LITEDB_MAX_CHAIN_HOPS && nextPage != LITEDB_EMPTY_PAGE_ID;
                 ++hop) {
                std::span<const uint8_t> seg;
                uint16_t segPos = 0U;
                if (!readLiteDbSlot(dbBytes, nextPage, nextSlot, seg, segPos)) {
                    chainOk = false;
                    break;
                }
                // Continuation segments must carry Extend == 1 and be distinct blocks.
                if (seg[0] != 1U || !visited.insert({nextPage, segPos}).second) {
                    chainOk = false;
                    break;
                }
                const auto segPayload = seg.subspan(LITEDB_DATA_BLOCK_HEADER);
                if (assembled.size() + segPayload.size() > LITEDB_MAX_DOC_BYTES) {
                    chainOk = false;
                    break;
                }
                if (segPayload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                    return;
                }
                assembled.insert(assembled.end(), segPayload.begin(), segPayload.end());
                totalAssembledBytes += segPayload.size();
                nextPage = readLE32(seg.data() + 1U);
                nextSlot = seg[5U];
            }
            if (chainOk && nextPage == LITEDB_EMPTY_PAGE_ID) {
                ++totalDocs;
                onDoc(std::span<const uint8_t>(assembled.data(), assembled.size()));
            }
        }
    }
}

struct BsonField {
    uint8_t type = 0;
    std::string_view key;
    std::span<const uint8_t> raw;
    uint8_t binarySubtype = 0;
    std::string_view strVal;
    int64_t intVal = 0;
    double doubleVal = 0.0;
    bool boolVal = false;
};

template <typename OnField>
bool walkBsonDocument(std::span<const uint8_t> doc, int depth, OnField&& onField) {
    if (depth > MAX_BSON_DEPTH || doc.size() < 5U) return false;
    const auto declaredLen = static_cast<int32_t>(readLE32(doc.data()));
    if (declaredLen < 5 || static_cast<size_t>(declaredLen) > doc.size()) return false;
    const auto end = static_cast<size_t>(declaredLen);
    if (doc[end - 1U] != 0U) return false;

    size_t pos = 4U;
    while (pos < end - 1U) {
        const uint8_t type = doc[pos++];
        if (type == 0U) break;
        const size_t keyStart = pos;
        while (pos < end - 1U && doc[pos] != 0U) ++pos;
        if (pos >= end - 1U) return false;
        const std::string_view key(reinterpret_cast<const char*>(doc.data() + keyStart),
                                   pos - keyStart);
        ++pos; // consume NUL

        BsonField field;
        field.type = type;
        field.key = key;

        switch (type) {
        case 0x01U: { // double
            if (pos + 8U > end) return false;
            double v = 0.0;
            std::memcpy(&v, doc.data() + pos, 8U);
            field.doubleVal = v;
            pos += 8U;
            break;
        }
        case 0x02U:
        case 0x0DU: { // UTF-8 string or JS code
            if (pos + 4U > end) return false;
            const auto slen = static_cast<int32_t>(readLE32(doc.data() + pos));
            pos += 4U;
            if (slen < 1 || pos + static_cast<size_t>(slen) > end) return false;
            field.strVal = std::string_view(reinterpret_cast<const char*>(doc.data() + pos),
                                            static_cast<size_t>(slen - 1));
            pos += static_cast<size_t>(slen);
            break;
        }
        case 0x03U:
        case 0x04U: { // embedded document / array
            if (pos + 4U > end) return false;
            const auto subLen = static_cast<int32_t>(readLE32(doc.data() + pos));
            if (subLen < 5 || pos + static_cast<size_t>(subLen) > end) return false;
            field.raw = doc.subspan(pos, static_cast<size_t>(subLen));
            pos += static_cast<size_t>(subLen);
            break;
        }
        case 0x05U: { // binary
            if (pos + 5U > end) return false;
            const auto blen = static_cast<int32_t>(readLE32(doc.data() + pos));
            const uint8_t subtype = doc[pos + 4U];
            pos += 5U;
            if (blen < 0 || pos + static_cast<size_t>(blen) > end) return false;
            field.binarySubtype = subtype;
            field.raw = doc.subspan(pos, static_cast<size_t>(blen));
            pos += static_cast<size_t>(blen);
            break;
        }
        case 0x07U: // ObjectId
            if (pos + 12U > end) return false;
            field.raw = doc.subspan(pos, 12U);
            pos += 12U;
            break;
        case 0x08U: // bool
            if (pos + 1U > end) return false;
            field.boolVal = doc[pos++] != 0U;
            break;
        case 0x09U: // UTC datetime (ms)
        case 0x11U: // Timestamp
        case 0x12U: // Int64
            if (pos + 8U > end) return false;
            field.intVal = readLE64s(doc.data() + pos);
            pos += 8U;
            break;
        case 0x0AU: // Null
        case 0xFFU: // MinKey
        case 0x7FU: // MaxKey
            break;
        case 0x0BU: { // Regex (two cstrings)
            for (int part = 0; part < 2; ++part) {
                while (pos < end - 1U && doc[pos] != 0U) ++pos;
                if (pos >= end - 1U) return false;
                ++pos;
            }
            break;
        }
        case 0x10U: // Int32
            if (pos + 4U > end) return false;
            field.intVal = static_cast<int32_t>(readLE32(doc.data() + pos));
            pos += 4U;
            break;
        case 0x13U: // Decimal128
            if (pos + 16U > end) return false;
            pos += 16U;
            break;
        default:
            return false;
        }
        onField(field);
    }
    return true;
}

std::string bsonFieldToGuid(const BsonField& f) {
    if (f.type == 0x05U && f.raw.size() == 16U &&
        (f.binarySubtype == 0x03U || f.binarySubtype == 0x04U)) {
        return formatGuidUuid(f.raw.data(), f.binarySubtype);
    }
    if (f.type == 0x02U && f.strVal.size() == 36U && f.strVal[8] == '-' && f.strVal[13] == '-' &&
        f.strVal[18] == '-' && f.strVal[23] == '-') {
        std::string out(f.strVal);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return asciiLower(static_cast<char>(c)); });
        return out;
    }
    return {};
}

// ---- XML Entity Unescaping (Xbox MicrosoftGame.config) ----------------------

std::string decodeXmlEntities(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] == '&') {
            const std::string_view rem = input.substr(i);
            if (rem.starts_with("&amp;")) {
                out.push_back('&');
                i += 5U;
                continue;
            }
            if (rem.starts_with("&lt;")) {
                out.push_back('<');
                i += 4U;
                continue;
            }
            if (rem.starts_with("&gt;")) {
                out.push_back('>');
                i += 4U;
                continue;
            }
            if (rem.starts_with("&quot;")) {
                out.push_back('"');
                i += 6U;
                continue;
            }
            if (rem.starts_with("&apos;")) {
                out.push_back('\'');
                i += 6U;
                continue;
            }
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string extractXmlAttr(std::string_view tagBody, std::string_view attrName) {
    size_t pos = 0;
    while (pos < tagBody.size()) {
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        const size_t nameStart = pos;
        while (pos < tagBody.size() && tagBody[pos] != '=' && tagBody[pos] != '/' &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) == 0) {
            ++pos;
        }
        const std::string_view name = tagBody.substr(nameStart, pos - nameStart);
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        if (pos >= tagBody.size() || tagBody[pos] != '=') {
            if (pos < tagBody.size()) ++pos;
            continue;
        }
        ++pos;
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        if (pos >= tagBody.size()) break;
        const char quote = tagBody[pos];
        if (quote != '"' && quote != '\'') continue;
        ++pos;
        const size_t valStart = pos;
        while (pos < tagBody.size() && tagBody[pos] != quote) ++pos;
        const std::string_view val = tagBody.substr(valStart, pos - valStart);
        if (pos < tagBody.size()) ++pos;
        if (eqCi(name, attrName)) return decodeXmlEntities(val);
    }
    return {};
}

// Strip single or double YAML quotes around a scalar value.
std::string unquoteYamlScalar(std::string_view raw) {
    raw = trimSv(raw);
    if (raw.size() >= 2U && ((raw.front() == '"' && raw.back() == '"') ||
                             (raw.front() == '\'' && raw.back() == '\''))) {
        raw.remove_prefix(1U);
        raw.remove_suffix(1U);
    }
    return std::string(raw);
}

} // namespace

// ---- Security & Image Magic-Byte Helpers ------------------------------------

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
    // Reject Windows UNC/SMB shares (`\\server\share`, `//server/share`, `\\?\UNC\...`, etc.).
    if (t.size() >= 2U && ((t[0] == '\\' && t[1] == '\\') || (t[0] == '/' && t[1] == '/'))) {
        return true;
    }
    // Reject `data:` and `file:` URIs (with or without `//`).
    if (startsWithCi(t, "data:") || startsWithCi(t, "file:")) return true;
    // Reject any RFC 3986 URI scheme `^[A-Za-z][A-Za-z0-9+.-]*://` while allowing
    // Windows drive letters like `C:\...` or `C:/...` (single ASCII alpha + `:` not followed by
    // `//`).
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

std::string sha256HexLower(std::string_view input) {
    std::array<uint32_t, 8> state = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
    };
    const auto* data = reinterpret_cast<const uint8_t*>(input.data());
    const size_t totalLen = input.size();
    size_t offset = 0;
    while (offset + 64U <= totalLen) {
        sha256Compress(state, data + offset);
        offset += 64U;
    }

    uint8_t tail[128] = {};
    const size_t rem = totalLen - offset;
    if (rem > 0U) std::memcpy(tail, data + offset, rem);
    tail[rem] = 0x80U;
    const size_t paddedLen = (rem + 9U <= 64U) ? 64U : 128U;
    const uint64_t bitLen = static_cast<uint64_t>(totalLen) * 8ULL;
    writeBE32(tail + paddedLen - 8U, static_cast<uint32_t>(bitLen >> 32U));
    writeBE32(tail + paddedLen - 4U, static_cast<uint32_t>(bitLen & 0xFFFFFFFFU));

    sha256Compress(state, tail);
    if (paddedLen == 128U) sha256Compress(state, tail + 64U);

    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 8U; ++i) writeBE32(digest.data() + i * 4U, state[i]);
    return hexEncode(digest.data(), digest.size());
}

std::string heroicImageCacheFilename(std::string_view url) {
    const std::string_view trimmed = trimSv(url);
    if (trimmed.empty()) return {};
    return sha256HexLower(trimmed);
}

// ---- Steam Parsers ----------------------------------------------------------

std::vector<std::string> parseSteamLibraryFolders(std::string_view vdfText) {
    VdfLexer lex{vdfText, 0};
    std::vector<VdfNode> roots;
    parseVdfBlock(lex, roots, 0);

    std::vector<std::string> out;
    for (const VdfNode& root : roots) {
        if (!root.isSection) continue;
        if (!eqCi(root.key, "libraryfolders")) continue;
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

    // Streaming stack walk so multi-MB localconfig.vdf files never allocate an AST.
    std::vector<std::string> path;
    path.reserve(16U);

    auto inSteamAppsEntry = [&path]() -> std::optional<uint64_t> {
        // Expect ... Software / Valve / Steam / apps / <appId>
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
                // Drain over-deep block cleanly.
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

bool isSteamHashedCacheSubdirName(std::string_view dirName) noexcept {
    if (dirName.size() != 40U) return false;
    return std::all_of(dirName.begin(), dirName.end(), isAsciiHex);
}

std::vector<std::string> steamCustomGridCandidateNames(uint64_t appIdOrU32,
                                                       std::string_view variant) {
    const std::string id = std::to_string(appIdOrU32);
    if (eqCi(variant, "hero")) { return {id + "_hero.png", id + "_hero.jpg", id + "_hero.webp"}; }
    if (eqCi(variant, "logo")) { return {id + "_logo.png", id + "_logo.jpg", id + "_logo.webp"}; }
    if (eqCi(variant, "icon")) { return {id + "_icon.png", id + "_icon.jpg", id + "_icon.webp"}; }
    // Cover / capsule: portrait `<id>p.*` first, wide `<id>.*` fallback.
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
    // Cover / capsule: 2:3 portrait box art preferred, header fallback.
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
    // Default: "cover" / "capsule" (portrait grid tile preferred, header fallback).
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

// ---- Playnite 9/10 LiteDB v5 & Playnite 8 JSON Parsers ----------------------

std::optional<std::string> parsePlayniteConfigDatabasePath(std::string_view configJsonText) {
    Json root;
    if (!jsonParse(std::string(configJsonText), root) || !root.is_object()) return std::nullopt;
    std::string dbPath = jsonStr(root, "DatabasePath");
    if (dbPath.empty() || isRemoteUrl(dbPath)) return std::nullopt;
    return dbPath;
}

// Parses Playnite 9/10 LiteDB v5 games.db BSON documents into offline game
// records, skipping internal LiteDB system documents and deduplicating by GUID.
std::vector<PlayniteGameRecord> parsePlayniteLiteDbGames(std::span<const uint8_t> dbBytes) {
    std::vector<PlayniteGameRecord> out;
    std::set<std::string> seenGuids;

    forEachLiteDbBsonDocument(dbBytes, [&](std::span<const uint8_t> doc) {
        PlayniteGameRecord rec;
        bool sawGuidId = false;
        bool isSystemColDoc = false;

        // Walk top-level BSON fields, rejecting remote art URLs and bounding casts.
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
                // Playtime is stored in seconds; clamp finite doubles before casting.
                uint64_t secs = 0;
                if ((f.type == 0x10U || f.type == 0x12U) && f.intVal > 0) {
                    secs = static_cast<uint64_t>(f.intVal);
                } else if (f.type == 0x01U && std::isfinite(f.doubleVal) && f.doubleVal > 0.0) {
                    constexpr double MAX_SECS =
                        static_cast<double>(std::numeric_limits<uint32_t>::max()) * 60.0;
                    const double clamped = std::min(f.doubleVal, MAX_SECS);
                    secs = static_cast<uint64_t>(clamped);
                }
                rec.playtimeMinutes = static_cast<uint32_t>(
                    std::min<uint64_t>(secs / 60ULL, std::numeric_limits<uint32_t>::max()));
            } else if (f.key == "LastActivity") {
                // Normalize BSON UTC ms, integer epoch, or ISO-8601 strings to UTC seconds.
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
                // Local artwork references only; remote URLs and traversal are dropped.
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

// ---- Heroic Games Launcher Parsers ------------------------------------------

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
        // Local sideload artwork paths only (reject http/https remote URLs).
        g.artPath = sanitizeOfflineLocalPath(jsonStr(item, "art_square"));
        if (g.artPath.empty()) g.artPath = sanitizeOfflineLocalPath(jsonStr(item, "art_cover"));
        g.heroArtPath = sanitizeOfflineLocalPath(jsonStr(item, "art_cover"));
        out.push_back(std::move(g));
    }
    return out;
}

// ---- Lutris, Epic, GOG, Xbox & XDG .desktop Parsers -------------------------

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
        g.slug = slug;
        g.name = name;
        g.installDir = jsonStr(item, "directory");
        g.runner = jsonStr(item, "runner");
        out.push_back(std::move(g));
    }
    return out;
}

std::optional<DiscoveredLauncherGame> parseLutrisYamlGame(std::string_view yamlText,
                                                          std::string_view filenameStem) {
    DiscoveredLauncherGame g;
    g.source = "lutris";
    std::string currentSection;

    size_t pos = 0;
    while (pos < yamlText.size()) {
        size_t eol = yamlText.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos) ? yamlText.substr(pos)
                                                                : yamlText.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? yamlText.size() : (eol + 1U);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);

        size_t indent = 0;
        while (indent < line.size() && line[indent] == ' ') ++indent;
        std::string_view content = line.substr(indent);
        if (content.empty() || content.front() == '#') continue;

        const size_t colon = content.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = trimSv(content.substr(0, colon));
        const std::string_view rest = trimSv(content.substr(colon + 1U));

        if (indent == 0U) {
            if (rest.empty()) {
                currentSection = std::string(key);
                continue;
            }
            currentSection.clear();
            const std::string val = unquoteYamlScalar(rest);
            if (eqCi(key, "name")) {
                g.name = val;
            } else if (eqCi(key, "game_slug") || eqCi(key, "slug")) {
                g.slug = val;
            } else if (eqCi(key, "runner")) {
                g.runner = val;
            } else if (eqCi(key, "year")) {
                if (const auto y = parseU64(val); y && *y >= 1970U && *y <= 2100U) {
                    g.releaseYear = static_cast<uint16_t>(*y);
                }
            } else if (eqCi(key, "hidden") && eqCi(val, "true")) {
                g.hidden = true;
            }
        } else if (eqCi(currentSection, "game")) {
            const std::string val = unquoteYamlScalar(rest);
            if (eqCi(key, "exe")) {
                g.executable = val;
            } else if (eqCi(key, "working_dir") || eqCi(key, "prefix")) {
                if (g.installDir.empty() || eqCi(key, "working_dir")) g.installDir = val;
            }
        }
    }

    if (g.hidden) return std::nullopt;
    if (g.slug.empty() && !filenameStem.empty()) {
        // Strip trailing `-<epoch>` Lutris config filename suffix (e.g. `celeste-1700000000`).
        std::string_view stem = filenameStem;
        const size_t dash = stem.rfind('-');
        if (dash != std::string_view::npos && dash > 0U && isAllDigits(stem.substr(dash + 1U))) {
            stem = stem.substr(0, dash);
        }
        g.slug = std::string(stem);
    }
    if (g.slug.empty()) return std::nullopt;
    if (g.name.empty()) g.name = g.slug;
    g.id = "lutris:" + g.slug;
    return g;
}

std::string EpicManifestItem::launchUri() const {
    if (catalogNamespace.empty() || catalogItemId.empty() || appName.empty()) return {};
    return "com.epicgames.launcher://apps/" + catalogNamespace + "%3A" + catalogItemId + "%3A" +
           appName + "?action=launch&silent=true";
}

std::optional<EpicManifestItem> parseEpicManifestItem(std::string_view jsonText) {
    Json obj;
    if (!jsonParse(std::string(jsonText), obj) || !obj.is_object()) return std::nullopt;
    if (jsonBool(obj, "bIsIncompleteInstall", false)) return std::nullopt;

    const std::string appName = jsonStr(obj, "AppName");
    const std::string displayName = jsonStr(obj, "DisplayName");
    if (appName.empty() || displayName.empty()) return std::nullopt;

    // Exclude DLC / add-on manifests whose MainGameAppName differs from AppName.
    const std::string mainGame = jsonStr(obj, "MainGameAppName");
    if (!mainGame.empty() && mainGame != appName) return std::nullopt;

    // Filter AppCategories: require "games" when categories are listed.
    if (obj.contains("AppCategories") && obj["AppCategories"].is_array() &&
        !obj["AppCategories"].empty()) {
        bool hasGames = false;
        for (const Json& cat : obj["AppCategories"]) {
            if (cat.is_string() && eqCi(cat.get<std::string>(), "games")) {
                hasGames = true;
                break;
            }
        }
        if (!hasGames) return std::nullopt;
    }

    EpicManifestItem item;
    item.appName = appName;
    item.displayName = displayName;
    item.installLocation = jsonStr(obj, "InstallLocation");
    item.launchExecutable = jsonStr(obj, "LaunchExecutable");
    item.catalogNamespace = jsonStr(obj, "CatalogNamespace");
    item.catalogItemId = jsonStr(obj, "CatalogItemId");
    uint64_t sz = 0;
    if (jsonTryU64(obj, "InstallSize", sz)) item.installSize = sz;
    return item;
}

std::optional<GogGameInfo> parseGogGameInfo(std::string_view jsonText) {
    Json obj;
    if (!jsonParse(std::string(jsonText), obj) || !obj.is_object()) return std::nullopt;
    const std::string gameId = jsonStr(obj, "gameId");
    const std::string name = jsonStr(obj, "name");
    if (gameId.empty() || name.empty()) return std::nullopt;

    // Exclude DLC entries whose rootGameId points to a parent base game.
    const std::string rootGameId = jsonStr(obj, "rootGameId");
    if (!rootGameId.empty() && rootGameId != gameId) return std::nullopt;

    GogGameInfo info;
    info.gameId = gameId;
    info.name = name;
    if (obj.contains("playTasks") && obj["playTasks"].is_array()) {
        const Json* fallback = nullptr;
        const Json* primary = nullptr;
        for (const Json& task : obj["playTasks"]) {
            if (!task.is_object()) continue;
            if (!eqCi(jsonStr(task, "type"), "FileTask")) continue;
            if (jsonStr(task, "path").empty()) continue;
            if (jsonBool(task, "isPrimary", false)) {
                primary = &task;
                break;
            }
            if (fallback == nullptr) fallback = &task;
        }
        const Json* chosen = primary != nullptr ? primary : fallback;
        if (chosen != nullptr) {
            info.primaryExecutable = jsonStr(*chosen, "path");
            info.primaryArguments = jsonStr(*chosen, "arguments");
            info.workingDir = jsonStr(*chosen, "workingDir");
        }
    }
    return info;
}

std::optional<XboxGameConfig> parseXboxMicrosoftGameConfig(std::string_view xmlText) {
    XboxGameConfig cfg;
    size_t pos = 0;
    while (pos < xmlText.size()) {
        const size_t lt = xmlText.find('<', pos);
        if (lt == std::string_view::npos) break;
        if (xmlText.substr(lt).starts_with("<!--")) {
            const size_t endComment = xmlText.find("-->", lt + 4U);
            if (endComment == std::string_view::npos) break;
            pos = endComment + 3U;
            continue;
        }
        const size_t gt = xmlText.find('>', lt + 1U);
        if (gt == std::string_view::npos) break;
        const std::string_view inner = trimSv(xmlText.substr(lt + 1U, gt - lt - 1U));
        pos = gt + 1U;
        if (inner.empty() || inner.front() == '?' || inner.front() == '!' || inner.front() == '/') {
            continue;
        }
        size_t nameEnd = 0;
        while (nameEnd < inner.size() && inner[nameEnd] != '/' &&
               std::isspace(static_cast<unsigned char>(inner[nameEnd])) == 0) {
            ++nameEnd;
        }
        const std::string_view tagName = inner.substr(0, nameEnd);
        const std::string_view attrs = inner.substr(nameEnd);

        if (eqCi(tagName, "Identity")) {
            if (cfg.identityName.empty()) cfg.identityName = extractXmlAttr(attrs, "Name");
        } else if (eqCi(tagName, "ShellVisuals")) {
            if (cfg.displayName.empty()) {
                cfg.displayName = extractXmlAttr(attrs, "DefaultDisplayName");
            }
            if (cfg.square480Logo.empty()) {
                cfg.square480Logo =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "Square480x480Logo"));
            }
            if (cfg.square150Logo.empty()) {
                cfg.square150Logo =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "Square150x150Logo"));
            }
            if (cfg.splashScreenImage.empty()) {
                cfg.splashScreenImage =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "SplashScreenImage"));
            }
            if (cfg.storeLogo.empty()) {
                cfg.storeLogo = sanitizeOfflineLocalPath(extractXmlAttr(attrs, "StoreLogo"));
            }
        } else if (eqCi(tagName, "Executable")) {
            if (cfg.executableName.empty()) {
                cfg.executableName = extractXmlAttr(attrs, "Name");
                cfg.executableId = extractXmlAttr(attrs, "Id");
            }
        }
    }
    if (cfg.displayName.empty()) return std::nullopt;
    return cfg;
}

std::optional<XdgDesktopGameEntry> parseXdgDesktopGameEntry(std::string_view desktopText,
                                                            std::string_view filenameStem) {
    if (filenameStem.empty()) return std::nullopt;
    bool inDesktopEntry = false;
    bool isApplication = false;
    bool isGame = false;
    bool noDisplay = false;
    bool hidden = false;
    XdgDesktopGameEntry entry;
    entry.id = "xdg:" + std::string(filenameStem);

    size_t pos = 0;
    while (pos < desktopText.size()) {
        const size_t eol = desktopText.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos)
                                    ? desktopText.substr(pos)
                                    : desktopText.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? desktopText.size() : (eol + 1U);
        line = trimSv(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            inDesktopEntry = (line == "[Desktop Entry]");
            continue;
        }
        if (!inDesktopEntry) continue;
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trimSv(line.substr(0, eq));
        const std::string_view val = trimSv(line.substr(eq + 1U));

        if (key == "Type") {
            isApplication = (val == "Application");
        } else if (key == "NoDisplay") {
            noDisplay = eqCi(val, "true");
        } else if (key == "Hidden") {
            hidden = eqCi(val, "true");
        } else if (key == "Name" && entry.name.empty()) {
            entry.name = std::string(val);
        } else if (key == "Exec" && entry.execCommand.empty()) {
            entry.execCommand = std::string(val);
        } else if (key == "Icon" && entry.iconName.empty()) {
            entry.iconName = std::string(val);
        } else if (key == "Path" && entry.workingDir.empty()) {
            entry.workingDir = std::string(val);
        } else if (key == "Categories") {
            size_t cpos = 0;
            while (cpos <= val.size()) {
                const size_t semi = val.find(';', cpos);
                const std::string_view cat = (semi == std::string_view::npos)
                                                 ? val.substr(cpos)
                                                 : val.substr(cpos, semi - cpos);
                if (cat == "Game") {
                    isGame = true;
                    break;
                }
                if (semi == std::string_view::npos) break;
                cpos = semi + 1U;
            }
        }
    }
    if (!isApplication || !isGame || noDisplay || hidden || entry.name.empty() ||
        entry.execCommand.empty()) {
        return std::nullopt;
    }
    return entry;
}

} // namespace satellite::screen
