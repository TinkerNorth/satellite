// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/byte_order.h"
#include "core/screen/steam_vdf.h"
#include "core/sha256_provider.h"
#include "net/sha256_util.h"
#include "test_util.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace satellite;
using namespace satellite::screen;

namespace {

// ---- Binary VDF Builder Helpers (shortcuts.vdf) -----------------------------
void binAppendStr(std::vector<uint8_t>& buf, std::string_view s) {
    buf.insert(buf.end(), s.begin(), s.end());
    buf.push_back(0U);
}

void binAppendKvStr(std::vector<uint8_t>& buf, std::string_view k, std::string_view v) {
    buf.push_back(0x01U);
    binAppendStr(buf, k);
    binAppendStr(buf, v);
}

void binAppendKvU32(std::vector<uint8_t>& buf, std::string_view k, uint32_t v) {
    buf.push_back(0x02U);
    binAppendStr(buf, k);
    uint8_t le[4] = {};
    writeLE32(le, v);
    buf.insert(buf.end(), le, le + 4U);
}

// ---- Synthetic LiteDB v5 + BSON Builder Helpers (Playnite 9/10) -------------
struct BsonBuilder {
    std::vector<uint8_t> body;

    void addString(std::string_view key, std::string_view val) {
        body.push_back(0x02U);
        binAppendStr(body, key);
        uint8_t le[4] = {};
        writeLE32(le, static_cast<uint32_t>(val.size() + 1U));
        body.insert(body.end(), le, le + 4U);
        binAppendStr(body, val);
    }

    void addBool(std::string_view key, bool val) {
        body.push_back(0x08U);
        binAppendStr(body, key);
        body.push_back(val ? 1U : 0U);
    }

    void addDouble(std::string_view key, double val) {
        body.push_back(0x01U);
        binAppendStr(body, key);
        uint8_t raw[8] = {};
        std::memcpy(raw, &val, sizeof(val));
        body.insert(body.end(), raw, raw + 8U);
    }

    void addInt32(std::string_view key, int32_t val) {
        body.push_back(0x10U);
        binAppendStr(body, key);
        uint8_t le[4] = {};
        writeLE32(le, static_cast<uint32_t>(val));
        body.insert(body.end(), le, le + 4U);
    }

    void addInt64Like(uint8_t type, std::string_view key, int64_t val) {
        body.push_back(type);
        binAppendStr(body, key);
        const auto u = static_cast<uint64_t>(val);
        uint8_t le[8] = {};
        writeLE32(le, static_cast<uint32_t>(u & 0xFFFFFFFFULL));
        writeLE32(le + 4U, static_cast<uint32_t>(u >> 32U));
        body.insert(body.end(), le, le + 8U);
    }

    void addInt64(std::string_view key, int64_t val) { addInt64Like(0x12U, key, val); }
    void addDateTime(std::string_view key, int64_t ms) { addInt64Like(0x09U, key, ms); }

    void addGuid(std::string_view key, const std::array<uint8_t, 16>& raw, uint8_t subtype) {
        body.push_back(0x05U);
        binAppendStr(body, key);
        uint8_t le[4] = {};
        writeLE32(le, 16U);
        body.insert(body.end(), le, le + 4U);
        body.push_back(subtype);
        body.insert(body.end(), raw.begin(), raw.end());
    }

    void addSubDoc(uint8_t type, std::string_view key, const std::vector<uint8_t>& subDoc) {
        body.push_back(type);
        binAppendStr(body, key);
        body.insert(body.end(), subDoc.begin(), subDoc.end());
    }

    std::vector<uint8_t> finish() const {
        std::vector<uint8_t> out(4U, 0U);
        out.insert(out.end(), body.begin(), body.end());
        out.push_back(0x00U);
        writeLE32(out.data(), static_cast<uint32_t>(out.size()));
        return out;
    }
};

constexpr size_t TEST_LITEDB_PAGE_SIZE = 8192U;

struct LiteDbBuilder {
    std::vector<uint8_t> bytes;
    uint32_t pageCount = 0;

    LiteDbBuilder() {
        // Page 0: Header page
        bytes.resize(TEST_LITEDB_PAGE_SIZE, 0U);
        bytes[4U] = 1U; // PageType::Header
        constexpr std::string_view MAGIC = "** This is a LiteDB file **";
        std::memcpy(bytes.data() + 32U, MAGIC.data(), MAGIC.size());
        bytes[59U] = 8U; // LiteDB v5 FileVersion
        pageCount = 1U;
    }

    uint32_t addDataPage() {
        const uint32_t id = pageCount++;
        const size_t start = bytes.size();
        bytes.resize(start + TEST_LITEDB_PAGE_SIZE, 0U);
        writeLE32(bytes.data() + start, id);
        bytes[start + 4U] = 4U;     // PageType::Data
        bytes[start + 30U] = 0xFFU; // HighestIndex = empty
        return id;
    }

    uint8_t writeBlock(uint32_t pageId, uint8_t slotIdx, uint16_t pos, bool extend,
                       uint32_t nextPageId, uint8_t nextSlotIdx, std::span<const uint8_t> payload) {
        const size_t start = static_cast<size_t>(pageId) * TEST_LITEDB_PAGE_SIZE;
        uint8_t* page = bytes.data() + start;
        const auto blockLen = static_cast<uint16_t>(6U + payload.size());
        page[pos] = extend ? 1U : 0U;
        writeLE32(page + pos + 1U, nextPageId);
        page[pos + 5U] = nextSlotIdx;
        std::memcpy(page + pos + 6U, payload.data(), payload.size());

        const size_t footerRel = TEST_LITEDB_PAGE_SIZE - (static_cast<size_t>(slotIdx) + 1U) * 4U;
        writeLE16(page + footerRel, blockLen);
        writeLE16(page + footerRel + 2U, pos);
        if (page[30U] == 0xFFU || slotIdx > page[30U]) page[30U] = slotIdx;
        page[22U] = static_cast<uint8_t>(page[22U] + 1U);
        return slotIdx;
    }
};

void testMagicSnifferAndCryptoHelpers() {
    TEST("sniffImageContentType verifies JPEG, PNG, WebP magic bytes and rejects bogus input");
    const std::array<uint8_t, 6> jpeg = {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U, 0x10U};
    const std::array<uint8_t, 12> png = {0x89U, 'P',   'N',   'G',   0x0DU, 0x0AU,
                                         0x1AU, 0x0AU, 0x00U, 0x00U, 0x00U, 0x0DU};
    const std::array<uint8_t, 16> webp = {'R', 'I', 'F', 'F', 0x24U, 0x00U, 0x00U, 0x00U,
                                          'W', 'E', 'B', 'P', 'V',   'P',   '8',   ' '};
    EXPECT_EQ(sniffImageContentType(jpeg), std::string_view("image/jpeg"));
    EXPECT_EQ(sniffImageContentType(png), std::string_view("image/png"));
    EXPECT_EQ(sniffImageContentType(webp), std::string_view("image/webp"));
    EXPECT(sniffImageContentType(std::string_view("<html>not an image</html>")).empty());
    EXPECT(sniffImageContentType(std::string_view("<svg></svg>")).empty());
    EXPECT(sniffImageContentType(std::string_view("RIFF1234WAVE")).empty());
    EXPECT(sniffImageContentType(std::string_view("\x89PNG")).empty());
    EXPECT(sniffImageContentType(std::string_view("")).empty());

    TEST("isRemoteUrl rejects URI schemes, file://, data:, and UNC/SMB shares while allowing local "
         "drive paths");
    EXPECT(isRemoteUrl("https://cdn.example.com/cover.jpg"));
    EXPECT(isRemoteUrl("  HTTP://127.0.0.1/img.png"));
    EXPECT(isRemoteUrl("ftp://files.example/art.png"));
    EXPECT(isRemoteUrl("file:///etc/passwd"));
    EXPECT(isRemoteUrl("FILE://localhost/C:/secret.png"));
    EXPECT(isRemoteUrl("file:C:/secret.png"));
    EXPECT(isRemoteUrl("smb://attacker/share/art.png"));
    EXPECT(isRemoteUrl("custom+scheme-1.0://host/img.png"));
    EXPECT(isRemoteUrl("data:image/png;base64,AAAA"));
    EXPECT(isRemoteUrl("\\\\attacker\\share\\cover.png"));
    EXPECT(isRemoteUrl("\\\\?\\UNC\\attacker\\share\\cover.png"));
    EXPECT(isRemoteUrl("//attacker/share/cover.png"));
    EXPECT(!isRemoteUrl("a1b2c3/cover.jpg"));
    EXPECT(!isRemoteUrl("C:\\Games\\cover.png"));
    EXPECT(!isRemoteUrl("C:/Games/cover.png"));
    EXPECT(!isRemoteUrl("/home/user/art/cover.png"));

    TEST("sha256HexLower matches FIPS 180-4 vectors and heroicImageCacheFilename");
    EXPECT_EQ(sha256HexLower(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256HexLower("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    EXPECT_EQ(heroicImageCacheFilename("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    EXPECT(heroicImageCacheFilename("   ").empty());
}

void testSteamLocalConfigShortcutsAndHashedArt() {
    TEST("parseSteamLocalConfigVdf extracts Playtime, Playtime2wks, LastPlayed, LaunchOptions");
    const std::string lcVdf = R"(
"UserLocalConfigStore"
{
    "friends"
    {
        "PersonaName"   "PlayerOne"
    }
    "Software"
    {
        "Valve"
        {
            "Steam"
            {
                "apps"
                {
                    "1091500"
                    {
                        "LastPlayed"    "1735241200"
                        "Playtime"      "4120"
                        "Playtime2wks"  "180"
                        "LaunchOptions" "--skipStartScreen"
                    }
                    "1245620"
                    {
                        "LastPlayed"    "1735000000"
                        "Playtime"      "950"
                    }
                }
            }
        }
    }
}
)";
    const auto lc = parseSteamLocalConfigVdf(lcVdf);
    EXPECT_EQ(lc.size(), size_t{2});
    EXPECT(lc.contains(1091500ULL));
    if (const auto it = lc.find(1091500ULL); it != lc.end()) {
        EXPECT_EQ(it->second.playtimeMinutes, uint32_t{4120});
        EXPECT_EQ(it->second.playtime2wksMinutes, uint32_t{180});
        EXPECT_EQ(it->second.lastPlayed, uint64_t{1735241200});
        EXPECT_EQ(it->second.launchOptions, std::string("--skipStartScreen"));
    }
    EXPECT(lc.contains(1245620ULL));
    if (const auto it = lc.find(1245620ULL); it != lc.end()) {
        EXPECT_EQ(it->second.playtimeMinutes, uint32_t{950});
        EXPECT_EQ(it->second.lastPlayed, uint64_t{1735000000});
    }

    TEST("parseSteamShortcutsVdf parses binary VDF, tags, explicit & legacy CRC appid, 64-bit ID");
    std::vector<uint8_t> vdf;
    vdf.push_back(0x00U);
    binAppendStr(vdf, "shortcuts");
    // Entry 0: explicit appid
    vdf.push_back(0x00U);
    binAppendStr(vdf, "0");
    binAppendKvU32(vdf, "appid", 0x9A1B2C3DU);
    binAppendKvStr(vdf, "AppName", "RetroArch");
    binAppendKvStr(vdf, "Exe", "\"/usr/bin/retroarch\"");
    binAppendKvStr(vdf, "StartDir", "/usr/bin");
    binAppendKvStr(vdf, "icon", "/home/deck/icons/retroarch.png");
    binAppendKvStr(vdf, "LaunchOptions", "-f");
    binAppendKvU32(vdf, "LastPlayTime", 1735100000U);
    vdf.push_back(0x00U);
    binAppendStr(vdf, "tags");
    binAppendKvStr(vdf, "0", "Emulators");
    binAppendKvStr(vdf, "1", "Favorites");
    vdf.push_back(0x08U); // end tags
    vdf.push_back(0x08U); // end entry 0
    // Entry 1: legacy entry without explicit appid (falls back to CRC32 | 0x80000000)
    vdf.push_back(0x00U);
    binAppendStr(vdf, "1");
    binAppendKvStr(vdf, "AppName", "Celeste Classic");
    binAppendKvStr(vdf, "Exe", "/games/celeste");
    vdf.push_back(0x08U); // end entry 1
    vdf.push_back(0x08U); // end shortcuts
    vdf.push_back(0x08U); // end root

    const auto shortcuts = parseSteamShortcutsVdf(vdf);
    EXPECT_EQ(shortcuts.size(), size_t{2});
    if (shortcuts.size() == 2U) {
        EXPECT_EQ(shortcuts[0].appId32, uint32_t{0x9A1B2C3DU});
        EXPECT_EQ(shortcuts[0].launchAppId64, (uint64_t{0x9A1B2C3DU} << 32ULL) | 0x02000000ULL);
        EXPECT_EQ(shortcuts[0].appName, std::string("RetroArch"));
        EXPECT_EQ(shortcuts[0].startDir, std::string("/usr/bin"));
        EXPECT_EQ(shortcuts[0].icon, std::string("/home/deck/icons/retroarch.png"));
        EXPECT_EQ(shortcuts[0].launchOptions, std::string("-f"));
        EXPECT_EQ(shortcuts[0].lastPlayTime, uint64_t{1735100000});
        EXPECT_EQ(shortcuts[0].tags.size(), size_t{2});

        const uint32_t expectedLegacy =
            computeSteamShortcutLegacyAppId32("/games/celeste", "Celeste Classic");
        EXPECT((expectedLegacy & 0x80000000U) != 0U);
        EXPECT_EQ(shortcuts[1].appId32, expectedLegacy);
        EXPECT_EQ(shortcuts[1].launchAppId64, computeSteamShortcutId64(expectedLegacy));
    }

    // Truncated / malformed binary VDF never crashes.
    const std::array<uint8_t, 5> corrupt = {0x00U, 's', 'h', 0xFFU, 0x02U};
    EXPECT(parseSteamShortcutsVdf(corrupt).empty());

    TEST("Steam art candidate planning covers custom grids, 2024+ SHA-1 hashed subdirs, and logo");
    const std::string validSha1 = "0123456789abcdef0123456789abcdef01234567";
    EXPECT(isSteamHashedCacheSubdirName(validSha1));
    EXPECT(!isSteamHashedCacheSubdirName("not-a-sha1"));
    EXPECT(!isSteamHashedCacheSubdirName("0123456789abcdef0123456789abcdef0123456g"));

    const auto coverPaths =
        steamArtCandidateRelativePaths(1091500, "cover", {validSha1, "bad-dir"});
    EXPECT(!coverPaths.empty());
    EXPECT(coverPaths[0].starts_with("1091500/" + validSha1 + "/"));
    const auto logoPaths = steamArtCandidateRelativePaths(1091500, "logo", {validSha1});
    EXPECT(!logoPaths.empty());
    EXPECT(logoPaths[0] == "1091500/" + validSha1 + "/logo_2x.png");
    const auto gridCover = steamCustomGridCandidateNames(1091500, "cover");
    EXPECT(!gridCover.empty() && gridCover[0] == "1091500p.png");
    const auto gridLogo = steamCustomGridCandidateNames(1091500, "logo");
    EXPECT(!gridLogo.empty() && gridLogo[0] == "1091500_logo.png");
}

void testPlayniteLiteDbV5AndPlaynite8() {
    TEST("parsePlayniteConfigDatabasePath parses config.json and rejects remote URLs");
    EXPECT_EQ(
        parsePlayniteConfigDatabasePath(R"({"DatabasePath":"D:\\Playnite\\library"})").value_or(""),
        std::string("D:\\Playnite\\library"));
    EXPECT(!parsePlayniteConfigDatabasePath(R"({"DatabasePath":"https://evil.example/db"})")
                .has_value());

    TEST("parsePlayniteLiteDbGames parses single-block + multi-block BSON, GUIDs, metadata, "
         "and rejects remote art URLs");
    // .NET Guid for 11223344-5566-7788-99aa-bbccddeeff00 (mixed-endian subtype 0x03)
    const std::array<uint8_t, 16> guid1Net = {0x44U, 0x33U, 0x22U, 0x11U, 0x66U, 0x55U,
                                              0x88U, 0x77U, 0x99U, 0xAAU, 0xBBU, 0xCCU,
                                              0xDDU, 0xEEU, 0xFFU, 0x00U};
    // RFC 4122 UUID for aabbccdd-1122-3344-5566-778899aabbcc (big-endian subtype 0x04)
    const std::array<uint8_t, 16> guid2Rfc = {0xAAU, 0xBBU, 0xCCU, 0xDDU, 0x11U, 0x22U,
                                              0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U,
                                              0x99U, 0xAAU, 0xBBU, 0xCCU};
    const std::array<uint8_t, 16> genreGuid = {0x10U, 0x20U, 0x30U, 0x40U, 0x50U, 0x60U,
                                               0x70U, 0x80U, 0x90U, 0xA0U, 0xB0U, 0xC0U,
                                               0xD0U, 0xE0U, 0xF0U, 0x01U};

    // Game 1: complete installed game with local art & genre array
    BsonBuilder genreArr;
    genreArr.addGuid("0", genreGuid, 0x04U);
    BsonBuilder g1;
    g1.addGuid("_id", guid1Net, 0x03U);
    g1.addString("Name", "Hades II");
    g1.addString("SortingName", "Hades 2");
    g1.addBool("IsInstalled", true);
    g1.addBool("Hidden", false);
    g1.addBool("Favorite", true);
    g1.addString("InstallDirectory", "D:\\Games\\HadesII");
    g1.addInt64("Playtime", 7260LL);                 // 121 minutes
    g1.addDateTime("LastActivity", 1735241200000LL); // 1735241200 s
    g1.addInt32("ReleaseYear", 2024);
    g1.addSubDoc(0x04U, "GenreIds", genreArr.finish());
    g1.addString("CoverImage", "11223344-5566-7788-99aa-bbccddeeff00\\cover.jpg");
    g1.addString("BackgroundImage", "11223344-5566-7788-99aa-bbccddeeff00\\bg.jpg");
    g1.addString("Icon", "11223344-5566-7788-99aa-bbccddeeff00\\icon.png");
    const auto g1Doc = g1.finish();

    // Game 2: split across 2 chained LiteDB DataBlocks; carries remote URLs & traversal that MUST
    // be rejected!
    BsonBuilder relDoc;
    relDoc.addDateTime("ReleaseDate", 1607558400000LL); // 2020-12-10 UTC -> year 2020
    BsonBuilder g2;
    g2.addGuid("_id", guid2Rfc, 0x04U);
    g2.addString("Name", "Cyberpunk 2077");
    g2.addBool("IsInstalled", true);
    g2.addBool("Hidden", false);
    g2.addSubDoc(0x03U, "ReleaseDate", relDoc.finish());
    g2.addString("CoverImage", "https://images.igdb.com/remote-cover.jpg");
    g2.addString("BackgroundImage", "..\\..\\Windows\\win.ini");
    g2.addString("Icon", "http://example.com/icon.png");
    const auto g2Doc = g2.finish();

    // System collection metadata doc (must be skipped cleanly).
    BsonBuilder sysDoc;
    sysDoc.addString("_id", "$cols");
    sysDoc.addString("Name", "games");
    const auto sysBytes = sysDoc.finish();

    LiteDbBuilder db;
    const uint32_t p1 = db.addDataPage();
    const uint32_t p2 = db.addDataPage();
    db.writeBlock(p1, 0, 32, false, 0xFFFFFFFFU, 0, g1Doc);
    const size_t split = g2Doc.size() / 2U;
    db.writeBlock(p1, 1, 512, false, p2, 0, std::span<const uint8_t>(g2Doc.data(), split));
    db.writeBlock(p2, 0, 32, true, 0xFFFFFFFFU, 0,
                  std::span<const uint8_t>(g2Doc.data() + split, g2Doc.size() - split));
    db.writeBlock(p2, 1, 512, false, 0xFFFFFFFFU, 0, sysBytes);

    const auto games = parsePlayniteLiteDbGames(db.bytes);
    EXPECT_EQ(games.size(), size_t{2});
    if (games.size() == 2U) {
        EXPECT_EQ(games[0].guid, std::string("11223344-5566-7788-99aa-bbccddeeff00"));
        EXPECT_EQ(games[0].name, std::string("Hades II"));
        EXPECT_EQ(games[0].sortTitle, std::string("Hades 2"));
        EXPECT(games[0].installed);
        EXPECT(!games[0].hidden);
        EXPECT(games[0].favorite);
        EXPECT_EQ(games[0].playtimeMinutes, uint32_t{121});
        EXPECT_EQ(games[0].lastPlayed, uint64_t{1735241200});
        EXPECT_EQ(games[0].releaseYear, uint16_t{2024});
        EXPECT_EQ(games[0].genreIds.size(), size_t{1});
        EXPECT_EQ(games[0].genreIds[0], std::string("10203040-5060-7080-90a0-b0c0d0e0f001"));
        EXPECT_EQ(games[0].coverImage,
                  std::string("11223344-5566-7788-99aa-bbccddeeff00\\cover.jpg"));

        EXPECT_EQ(games[1].guid, std::string("aabbccdd-1122-3344-5566-778899aabbcc"));
        EXPECT_EQ(games[1].name, std::string("Cyberpunk 2077"));
        EXPECT_EQ(games[1].releaseYear, uint16_t{2020});
        // Strict offline & traversal rejection:
        EXPECT(games[1].coverImage.empty());
        EXPECT(games[1].backgroundImage.empty());
        EXPECT(games[1].iconImage.empty());
    }

    TEST("parsePlayniteLiteDbNamedRefs resolves genres.db / sources.db GUID -> Name");
    BsonBuilder refBson;
    refBson.addGuid("_id", genreGuid, 0x04U);
    refBson.addString("Name", "Roguelike");
    LiteDbBuilder genresDb;
    const uint32_t gp = genresDb.addDataPage();
    genresDb.writeBlock(gp, 0, 32, false, 0xFFFFFFFFU, 0, refBson.finish());
    const auto refs = parsePlayniteLiteDbNamedRefs(genresDb.bytes);
    EXPECT_EQ(refs.size(), size_t{1});
    EXPECT_EQ(refs.at("10203040-5060-7080-90a0-b0c0d0e0f001"), std::string("Roguelike"));

    // Fuzz/corrupt LiteDB buffer safety check
    std::vector<uint8_t> corrupt(TEST_LITEDB_PAGE_SIZE * 2U, 0xAAU);
    EXPECT(parsePlayniteLiteDbGames(corrupt).empty());

    TEST("LiteDB v5 handles NaN/Inf/huge Playtime doubles safely without UB and blocks duplicate "
         "slot amplification + non-extend continuation segments");
    {
        const std::array<uint8_t, 16> gNan = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U,
                                              0x07U, 0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU,
                                              0x0DU, 0x0EU, 0x0FU, 0x10U};
        const std::array<uint8_t, 16> gInf = {0x02U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U,
                                              0x07U, 0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU,
                                              0x0DU, 0x0EU, 0x0FU, 0x11U};
        const std::array<uint8_t, 16> gHuge = {0x03U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U,
                                               0x07U, 0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU,
                                               0x0DU, 0x0EU, 0x0FU, 0x12U};
        const std::array<uint8_t, 16> gBadExt = {0x04U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U,
                                                 0x07U, 0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU,
                                                 0x0DU, 0x0EU, 0x0FU, 0x13U};
        BsonBuilder docNan;
        docNan.addGuid("_id", gNan, 0x04U);
        docNan.addString("Name", "NaN Playtime");
        docNan.addBool("IsInstalled", true);
        docNan.addDouble("Playtime", std::numeric_limits<double>::quiet_NaN());

        BsonBuilder docInf;
        docInf.addGuid("_id", gInf, 0x04U);
        docInf.addString("Name", "Inf Playtime");
        docInf.addBool("IsInstalled", true);
        docInf.addDouble("Playtime", std::numeric_limits<double>::infinity());

        BsonBuilder docHuge;
        docHuge.addGuid("_id", gHuge, 0x04U);
        docHuge.addString("Name", "Huge Playtime");
        docHuge.addBool("IsInstalled", true);
        docHuge.addDouble("Playtime", 1e30);
        docHuge.addString("CoverImage", "\\\\attacker\\share\\cover.jpg");
        docHuge.addString("Icon", "file:///etc/passwd");

        BsonBuilder docBadExt;
        docBadExt.addGuid("_id", gBadExt, 0x04U);
        docBadExt.addString("Name", "Bad Extend");
        docBadExt.addBool("IsInstalled", true);
        const auto badExtBytes = docBadExt.finish();

        LiteDbBuilder hostileDb;
        const uint32_t hp1 = hostileDb.addDataPage();
        const uint32_t hp2 = hostileDb.addDataPage();
        const auto nanBytes = docNan.finish();
        const auto infBytes = docInf.finish();
        const auto hugeBytes = docHuge.finish();
        hostileDb.writeBlock(hp1, 0, 32, false, 0xFFFFFFFFU, 0, nanBytes);
        hostileDb.writeBlock(hp1, 1, 256, false, 0xFFFFFFFFU, 0, infBytes);
        hostileDb.writeBlock(hp1, 2, 512, false, 0xFFFFFFFFU, 0, hugeBytes);

        // Alias slots 3..199 to the exact same byte offset (512) as slot 2 to simulate
        // hostile footer-slot amplification; deduplication must prevent repeated chain walks.
        uint8_t* const page1 =
            hostileDb.bytes.data() + static_cast<size_t>(hp1) * TEST_LITEDB_PAGE_SIZE;
        const auto hugeLen = static_cast<uint16_t>(6U + hugeBytes.size());
        for (unsigned slot = 3U; slot < 200U; ++slot) {
            const size_t footerRel = TEST_LITEDB_PAGE_SIZE - (size_t{slot} + 1U) * 4U;
            writeLE16(page1 + footerRel, hugeLen);
            writeLE16(page1 + footerRel + 2U, 512U);
        }
        page1[30U] = 199U;

        // Multi-block chain whose continuation block lacks Extend == 1 must be rejected.
        const size_t half = badExtBytes.size() / 2U;
        hostileDb.writeBlock(hp2, 0, 32, false, hp2, 1,
                             std::span<const uint8_t>(badExtBytes.data(), half));
        hostileDb.writeBlock(
            hp2, 1, 256, /*extend=*/false, 0xFFFFFFFFU, 0,
            std::span<const uint8_t>(badExtBytes.data() + half, badExtBytes.size() - half));

        const auto parsed = parsePlayniteLiteDbGames(hostileDb.bytes);
        EXPECT_EQ(parsed.size(), size_t{3});
        if (parsed.size() == 3U) {
            EXPECT_EQ(parsed[0].playtimeMinutes, uint32_t{0});
            EXPECT_EQ(parsed[1].playtimeMinutes, uint32_t{0});
            EXPECT_EQ(parsed[2].playtimeMinutes, std::numeric_limits<uint32_t>::max());
            EXPECT(parsed[2].coverImage.empty());
            EXPECT(parsed[2].iconImage.empty());
        }
    }

    TEST("Playnite 8 JSON fallback extracts metadata and strips remote art URLs");
    const auto p8 = parsePlayniteGameJson(
        R"({"Id":"g-8","Name":"Hollow Knight","SortingName":"Hollow Knight","IsInstalled":true,"Favorite":true,"Playtime":3600,"ReleaseYear":2017,"LastActivity":"2025-12-20T12:00:00Z","CoverImage":"https://evil.example/c.png","BackgroundImage":"g-8/bg.jpg"})");
    EXPECT(p8.has_value());
    if (p8) {
        EXPECT_EQ(p8->playtimeMinutes, uint32_t{60});
        EXPECT_EQ(p8->releaseYear, uint16_t{2017});
        EXPECT(p8->favorite);
        EXPECT(p8->lastPlayed > 1700000000ULL);
        EXPECT(p8->artPath.empty());
        EXPECT_EQ(p8->heroArtPath, std::string("g-8/bg.jpg"));
    }
}

void testHeroicLutrisEpicGogXboxAndXdg() {
    TEST("Heroic library_cache, timestamp.json, and sideload_apps parsers");
    const auto cache = parseHeroicLibraryCacheJson(R"({
        "library": [{
            "app_name": "Sugar",
            "title": "Rocket League",
            "art_cover": "https://cdn.heroic.local/rl_cover.jpg",
            "art_square": "https://cdn.heroic.local/rl_square.jpg",
            "art_logo": "https://cdn.heroic.local/rl_logo.png",
            "extra": {
                "releaseDate": "2015-07-07T00:00:00Z",
                "about": {"genres": ["Sports", "Racing"]}
            }
        }]
    })",
                                                   "legendary");
    EXPECT(cache.contains("Sugar"));
    if (const auto it = cache.find("Sugar"); it != cache.end()) {
        EXPECT_EQ(it->second.releaseYear, uint16_t{2015});
        EXPECT_EQ(it->second.genres.size(), size_t{2});
        EXPECT_EQ(it->second.coverCacheHash,
                  heroicImageCacheFilename("https://cdn.heroic.local/rl_cover.jpg"));
        EXPECT_EQ(it->second.squareCacheHash,
                  heroicImageCacheFilename("https://cdn.heroic.local/rl_square.jpg"));
        EXPECT_EQ(it->second.logoCacheHash,
                  heroicImageCacheFilename("https://cdn.heroic.local/rl_logo.png"));
    }

    const auto ts = parseHeroicTimestampJson(R"({
        "Sugar": {
            "firstPlayed": "2024-01-15T10:00:00Z",
            "lastPlayed": "2025-12-25T20:30:00Z",
            "totalPlayed": 435
        }
    })");
    EXPECT(ts.contains("Sugar"));
    if (const auto it = ts.find("Sugar"); it != ts.end()) {
        EXPECT_EQ(it->second.totalPlayedMinutes, uint32_t{435});
        EXPECT(it->second.lastPlayed > it->second.firstPlayed);
    }

    const auto sideload = parseHeroicSideloadJson(R"({
        "games": [{
            "app_name": "custom-1",
            "title": "Indie Demo",
            "folder_name": "/games/indie",
            "art_square": "/games/indie/cover.png",
            "art_cover": "https://remote.example/skip.png",
            "install": {"executable": "/games/indie/run.sh"}
        }]
    })");
    EXPECT_EQ(sideload.size(), size_t{1});
    if (sideload.size() == 1U) {
        EXPECT_EQ(sideload[0].runner, std::string("sideload"));
        EXPECT_EQ(sideload[0].artPath, std::string("/games/indie/cover.png"));
        EXPECT(sideload[0].heroArtPath.empty());
    }

    TEST("Lutris YAML parser strips filename timestamp suffix and reads nested game block");
    const auto lutrisYaml = parseLutrisYamlGame("name: \"Celeste\"\n"
                                                "runner: linux\n"
                                                "year: 2018\n"
                                                "game:\n"
                                                "  exe: /games/celeste/Celeste\n"
                                                "  working_dir: /games/celeste\n",
                                                "celeste-1700000000");
    EXPECT(lutrisYaml.has_value());
    if (lutrisYaml) {
        EXPECT_EQ(lutrisYaml->id, std::string("lutris:celeste"));
        EXPECT_EQ(lutrisYaml->slug, std::string("celeste"));
        EXPECT_EQ(lutrisYaml->name, std::string("Celeste"));
        EXPECT_EQ(lutrisYaml->releaseYear, uint16_t{2018});
        EXPECT_EQ(lutrisYaml->installDir, std::string("/games/celeste"));
    }

    TEST("Epic .item manifest filters incomplete installs, engines, and DLCs");
    const auto epicOk = parseEpicManifestItem(R"({
        "AppName": "bc2c95c6ff564a16b26644f1d3ac3c55",
        "MainGameAppName": "bc2c95c6ff564a16b26644f1d3ac3c55",
        "DisplayName": "Alan Wake 2",
        "InstallLocation": "C:\\Epic\\AlanWake2",
        "LaunchExecutable": "AlanWake2.exe",
        "CatalogNamespace": "c4763f236d08423eb47b4c3008779c84",
        "CatalogItemId": "11112222",
        "InstallSize": 92000000000,
        "bIsIncompleteInstall": false,
        "AppCategories": ["public", "games"]
    })");
    EXPECT(epicOk.has_value());
    if (epicOk) {
        EXPECT_EQ(epicOk->displayName, std::string("Alan Wake 2"));
        EXPECT_EQ(epicOk->installSize, uint64_t{92000000000});
        EXPECT(epicOk->launchUri().starts_with("com.epicgames.launcher://apps/"));
    }
    EXPECT(
        !parseEpicManifestItem(
             R"({"AppName":"x","DisplayName":"UE5","bIsIncompleteInstall":false,"AppCategories":["engines"]})")
             .has_value());
    EXPECT(
        !parseEpicManifestItem(
             R"({"AppName":"x","DisplayName":"Half","bIsIncompleteInstall":true,"AppCategories":["games"]})")
             .has_value());

    TEST("GOG goggame-*.info selects primary FileTask and rejects DLCs");
    const auto gogOk = parseGogGameInfo(R"({
        "gameId": "1207658924",
        "rootGameId": "1207658924",
        "name": "The Witcher 3: Wild Hunt",
        "playTasks": [
            {"type": "URLTask", "link": "https://gog.com"},
            {"type": "FileTask", "isPrimary": false, "path": "bin\\config.exe"},
            {"type": "FileTask", "isPrimary": true, "path": "bin\\x64\\witcher3.exe", "arguments": "--launcher-skip"}
        ]
    })");
    EXPECT(gogOk.has_value());
    if (gogOk) {
        EXPECT_EQ(gogOk->gameId, std::string("1207658924"));
        EXPECT_EQ(gogOk->primaryExecutable, std::string("bin\\x64\\witcher3.exe"));
        EXPECT_EQ(gogOk->primaryArguments, std::string("--launcher-skip"));
    }
    EXPECT(!parseGogGameInfo(R"({"gameId":"2","rootGameId":"1","name":"DLC"})").has_value());

    TEST(
        "Xbox MicrosoftGame.config XML extracts visuals, unescapes entities, and blocks traversal");
    const auto xbox = parseXboxMicrosoftGameConfig(R"(
        <?xml version="1.0" encoding="utf-8"?>
        <Game configVersion="1">
          <Identity Name="Microsoft.ForzaHorizon5" />
          <ExecutableList>
            <Executable Name="ForzaHorizon5.exe" Id="Game" />
          </ExecutableList>
          <ShellVisuals
            DefaultDisplayName="Forza Horizon 5 &amp; Rally"
            Square480x480Logo="Assets\Square480.png"
            Square150x150Logo="Assets\Square150.png"
            SplashScreenImage="Assets\Splash.png"
            StoreLogo="../escape.png" />
        </Game>
    )");
    EXPECT(xbox.has_value());
    if (xbox) {
        EXPECT_EQ(xbox->displayName, std::string("Forza Horizon 5 & Rally"));
        EXPECT_EQ(xbox->executableName, std::string("ForzaHorizon5.exe"));
        EXPECT_EQ(xbox->executableId, std::string("Game"));
        EXPECT_EQ(xbox->square480Logo, std::string("Assets\\Square480.png"));
        EXPECT_EQ(xbox->splashScreenImage, std::string("Assets\\Splash.png"));
        EXPECT(xbox->storeLogo.empty()); // "../escape.png" rejected!
    }

    TEST("Xbox XML decodes numeric character refs and handles '>' inside quoted attributes");
    const auto xboxRich = parseXboxMicrosoftGameConfig(
        R"(<Game><ShellVisuals DefaultDisplayName="A > B &#x2605; &#65;" /></Game>)");
    EXPECT(xboxRich.has_value());
    if (xboxRich) EXPECT_EQ(xboxRich->displayName, std::string("A > B \xE2\x98\x85 A"));

    TEST("XDG .desktop parser accepts Categories=Game and filters NoDisplay / non-games");
    const auto xdgGame = parseXdgDesktopGameEntry("[Desktop Entry]\n"
                                                  "Type=Application\n"
                                                  "Name=SuperTuxKart\n"
                                                  "Exec=supertuxkart %u\n"
                                                  "Icon=supertuxkart\n"
                                                  "Categories=Game;ArcadeGame;\n",
                                                  "supertuxkart");
    EXPECT(xdgGame.has_value());
    if (xdgGame) {
        EXPECT_EQ(xdgGame->id, std::string("xdg:supertuxkart"));
        EXPECT_EQ(xdgGame->name, std::string("SuperTuxKart"));
    }
    EXPECT(!parseXdgDesktopGameEntry(
                "[Desktop "
                "Entry]\nType=Application\nName=Hidden\nExec=x\nCategories=Game;\nNoDisplay=true\n",
                "hidden")
                .has_value());
    EXPECT(!parseXdgDesktopGameEntry(
                "[Desktop Entry]\nType=Application\nName=Editor\nExec=vim\nCategories=Utility;\n",
                "editor")
                .has_value());
}

} // namespace

int main() {
    satellite::setSha256Provider(&satellite::net::sha256Chunks);
    return satellite::test::runMain("test_steam_vdf", [] {
        testMagicSnifferAndCryptoHelpers();
        testSteamLocalConfigShortcutsAndHashedArt();
        testPlayniteLiteDbV5AndPlaynite8();
        testHeroicLutrisEpicGogXboxAndXdg();
    });
}
