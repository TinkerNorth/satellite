// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "test_util.h"

#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

void testFoundAppDefaultsAndVariants() {
    TEST("FoundApp keeps aggregate compatibility and D-104 additive defaults");
    const FoundApp minimal{"steam:1245620", "game", "ELDEN RING", false};
    EXPECT_EQ(minimal.id, std::string("steam:1245620"));
    EXPECT_EQ(minimal.name, std::string("ELDEN RING"));
    EXPECT(minimal.installed);
    EXPECT_EQ(minimal.lastPlayed, uint64_t{0});
    EXPECT_EQ(minimal.playtimeMinutes, uint32_t{0});
    EXPECT_EQ(minimal.sizeOnDiskBytes, uint64_t{0});
    EXPECT_EQ(minimal.releaseYear, uint16_t{0});
    EXPECT(minimal.genres.empty());
    EXPECT(!minimal.favorite);
    EXPECT(!minimal.hidden);
    EXPECT(!minimal.art.cover.available);
    EXPECT(!minimal.art.hero.available);
    EXPECT(!minimal.art.logo.available);
    EXPECT(!minimal.art.icon.available);

    TEST("AppArtVariant preserves Capsule alias for Cover and adds Logo");
    static_assert(AppArtVariant::Cover == AppArtVariant::Capsule);
    EXPECT(parseAppArtVariant("cover") == AppArtVariant::Capsule);
    EXPECT(parseAppArtVariant("CAPSULE") == AppArtVariant::Capsule);
    EXPECT(parseAppArtVariant("hero") == AppArtVariant::Hero);
    EXPECT(parseAppArtVariant("Banner") == AppArtVariant::Hero);
    EXPECT(parseAppArtVariant("logo") == AppArtVariant::Logo);
    EXPECT(parseAppArtVariant("LOGO") == AppArtVariant::Logo);
    EXPECT(parseAppArtVariant("icon") == AppArtVariant::Icon);
    EXPECT(parseAppArtVariant("unknown-variant") == AppArtVariant::Capsule);
    EXPECT_EQ(std::string(appArtVariantName(AppArtVariant::Capsule)), std::string("cover"));
    EXPECT_EQ(std::string(appArtVariantName(AppArtVariant::Hero)), std::string("hero"));
    EXPECT_EQ(std::string(appArtVariantName(AppArtVariant::Logo)), std::string("logo"));
    EXPECT_EQ(std::string(appArtVariantName(AppArtVariant::Icon)), std::string("icon"));
    EXPECT_EQ(std::string(appArtVariantAspect(AppArtVariant::Capsule)), std::string("2:3"));
    EXPECT_EQ(std::string(appArtVariantAspect(AppArtVariant::Hero)), std::string("16:9"));
    EXPECT_EQ(std::string(appArtVariantAspect(AppArtVariant::Logo)), std::string("wide"));
    EXPECT_EQ(std::string(appArtVariantAspect(AppArtVariant::Icon)), std::string("1:1"));
}

void testNormalizeSortTitleAndDeterministicOrder() {
    TEST("normalizeSortTitle lowercases ASCII and collapses whitespace");
    EXPECT_EQ(normalizeSortTitle("  The   Witcher 3  "), std::string("the witcher 3"));
    EXPECT_EQ(normalizeSortTitle("ELDEN\tRING\n"), std::string("elden ring"));
    EXPECT_EQ(normalizeSortTitle("   "), std::string(""));

    TEST("sortLibraryApps pins desktop 0 -> launchers -> running -> lastPlayed -> playtime -> "
         "sortTitle -> id");
    FoundApp desktop;
    desktop.id = "desktop";
    desktop.kind = "desktop";
    desktop.name = "Desktop";
    desktop.category = "desktop";
    desktop.running = true;

    FoundApp playnite;
    playnite.id = "playnite";
    playnite.kind = "playnite";
    playnite.name = "Playnite";
    playnite.category = "launcher";
    playnite.running = false;

    FoundApp steamBpm;
    steamBpm.id = "steamBigPicture";
    steamBpm.kind = "steamBigPicture";
    steamBpm.name = "Steam Big Picture";
    steamBpm.category = "launcher";
    steamBpm.running = true;

    FoundApp gameRunning;
    gameRunning.id = "steam:100";
    gameRunning.kind = "game";
    gameRunning.name = "Zeta Game";
    gameRunning.category = "game";
    gameRunning.running = true;
    gameRunning.lastPlayed = 10;

    FoundApp gameRecent;
    gameRecent.id = "steam:200";
    gameRecent.kind = "game";
    gameRecent.name = "Recent Game";
    gameRecent.category = "game";
    gameRecent.lastPlayed = 5000;
    gameRecent.playtimeMinutes = 20;

    FoundApp gameMostPlayed;
    gameMostPlayed.id = "steam:300";
    gameMostPlayed.kind = "game";
    gameMostPlayed.name = "Most Played";
    gameMostPlayed.category = "game";
    gameMostPlayed.lastPlayed = 1000;
    gameMostPlayed.playtimeMinutes = 900;

    FoundApp gameLessPlayedSameTime;
    gameLessPlayedSameTime.id = "steam:301";
    gameLessPlayedSameTime.kind = "game";
    gameLessPlayedSameTime.name = "Less Played";
    gameLessPlayedSameTime.category = "game";
    gameLessPlayedSameTime.lastPlayed = 1000;
    gameLessPlayedSameTime.playtimeMinutes = 100;

    FoundApp gameAlphaA;
    gameAlphaA.id = "gog:999";
    gameAlphaA.kind = "game";
    gameAlphaA.name = "The Alpha";
    gameAlphaA.sortTitle = "alpha";
    gameAlphaA.category = "game";

    FoundApp gameAlphaB;
    gameAlphaB.id = "epic:100";
    gameAlphaB.kind = "game";
    gameAlphaB.name = "Bravo";
    gameAlphaB.category = "game";

    FoundApp gameTie1;
    gameTie1.id = "epic:same";
    gameTie1.kind = "game";
    gameTie1.name = "Identical";
    gameTie1.category = "game";

    FoundApp gameTie2;
    gameTie2.id = "steam:same";
    gameTie2.kind = "game";
    gameTie2.name = "Identical";
    gameTie2.category = "game";

    std::vector<FoundApp> apps = {
        gameTie2,    gameAlphaB, gameLessPlayedSameTime, playnite,   desktop,
        gameTie1,    gameAlphaA, gameMostPlayed,         gameRecent, steamBpm,
        gameRunning,
    };
    sortLibraryApps(apps);

    EXPECT_EQ(apps.size(), size_t{11});
    if (apps.size() == 11U) {
        EXPECT_EQ(apps[0].id, std::string("desktop"));
        EXPECT_EQ(apps[1].id, std::string("steamBigPicture")); // running launcher first
        EXPECT_EQ(apps[2].id, std::string("playnite"));
        EXPECT_EQ(apps[3].id, std::string("steam:100")); // running game
        EXPECT_EQ(apps[4].id, std::string("steam:200")); // most recent lastPlayed
        EXPECT_EQ(apps[5].id, std::string("steam:300")); // higher playtime at tied lastPlayed
        EXPECT_EQ(apps[6].id, std::string("steam:301")); // lower playtime at tied lastPlayed
        EXPECT_EQ(apps[7].id, std::string("gog:999"));   // sortTitle "alpha" < "bravo"
        EXPECT_EQ(apps[8].id, std::string("epic:100"));  // "bravo"
        EXPECT_EQ(apps[9].id, std::string("epic:same")); // id tie-breaker: epic < steam
        EXPECT_EQ(apps[10].id, std::string("steam:same"));
    }
}

void testAppTablePreservesRichMetadata() {
    TEST("AppTable preserves D-104 metadata fields and keeps desktop slot stable");
    AppTable table;
    EXPECT_EQ(table.entry(DESKTOP_APP).category, std::string("desktop"));
    EXPECT(!table.entry(DESKTOP_APP).closable);

    FoundApp rich;
    rich.id = "steam:1091500";
    rich.kind = "game";
    rich.name = "Cyberpunk 2077";
    rich.sortTitle = "cyberpunk 2077";
    rich.source = "steam";
    rich.category = "game";
    rich.steamAppId = 1091500ULL;
    rich.lastPlayed = 1735241200ULL;
    rich.playtimeMinutes = 4120U;
    rich.sizeOnDiskBytes = 74892140544ULL;
    rich.releaseYear = 2020U;
    rich.genres = {"RPG", "Action"};
    rich.favorite = true;
    rich.art.cover = {true, "\"c-abc\"", "2:3"};
    rich.art.hero = {true, "\"h-def\"", "16:9"};
    rich.art.logo = {true, "\"l-123\"", ""};
    rich.hasArt = true;
    rich.artEtag = "\"c-abc\"";

    EXPECT_EQ(table.update({rich}, [](AppRef) { return false; }), size_t{0});
    const auto ref = table.find("steam:1091500");
    EXPECT(ref.has_value());
    if (ref) {
        const FoundApp& stored = table.entry(*ref);
        EXPECT_EQ(stored.playtimeMinutes, uint32_t{4120});
        EXPECT_EQ(stored.releaseYear, uint16_t{2020});
        EXPECT_EQ(stored.genres.size(), size_t{2});
        EXPECT(stored.favorite);
        EXPECT(stored.art.cover.available);
        EXPECT(stored.art.logo.available);
        EXPECT_EQ(stored.art.cover.aspect, std::string("2:3"));
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_app_table", [] {
        testFoundAppDefaultsAndVariants();
        testNormalizeSortTitleAndDeterministicOrder();
        testAppTablePreservesRichMetadata();
    });
}
