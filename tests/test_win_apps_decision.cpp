// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/screen/win_apps_decision.h"
#include "test_util.h"

#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

const WinAppEvaluation* findDetail(const WinAppsEvaluation& eval, std::string_view id) {
    for (const WinAppEvaluation& app : eval.details) {
        if (app.id == id) return &app;
    }
    return nullptr;
}

const FoundApp* findListed(const WinAppsEvaluation& eval, std::string_view id) {
    for (const FoundApp& app : eval.listed) {
        if (app.id == id) return &app;
    }
    return nullptr;
}

WinInstalledProduct makeSteamProduct(std::vector<std::string> localized = {}) {
    WinInstalledProduct p;
    p.id = std::string(STEAM_APP_ID);
    p.installDir = R"(C:\Program Files (x86)\Steam)";
    p.source = WinInstallSource::SteamRegistry;
    p.localizedTitles = std::move(localized);
    return p;
}

WinInstalledProduct makePlayniteProduct(WinInstallSource source = WinInstallSource::UriHandler) {
    WinInstalledProduct p;
    p.id = std::string(PLAYNITE_APP_ID);
    p.installDir = R"(C:\Users\alice\AppData\Local\Playnite)";
    p.executable = R"(C:\Users\alice\AppData\Local\Playnite\Playnite.FullscreenApp.exe)";
    p.source = source;
    return p;
}

void testPathHelpers() {
    TEST("path containment is case-insensitive, normalizes slashes and enforces folder boundaries");
    const std::string steamHelper =
        R"(C:\Program Files (x86)\Steam\bin\cef\cef.win7x64\steamwebhelper.exe)";
    const std::string steamDirSlash = "C:/Program Files (x86)/Steam";
    const std::string steamLowerExe = R"(c:\steam\steamwebhelper.exe)";
    const std::string steamDirTrail = R"(C:\Steam\)";
    const std::string steamExtraExe = R"(C:\SteamExtra\steamwebhelper.exe)";
    const std::string steamDir = R"(C:\Steam)";
    const std::string steamSubExe = R"(C:\Steam\a.exe)";
    EXPECT(winPathIsUnderDirectory(steamHelper, steamDirSlash));
    EXPECT(winPathIsUnderDirectory(steamLowerExe, steamDirTrail));
    EXPECT(!winPathIsUnderDirectory(steamExtraExe, steamDir));
    EXPECT(!winPathIsUnderDirectory(steamDir, steamDir));
    EXPECT(!winPathIsUnderDirectory("", steamDir));
    EXPECT(!winPathIsUnderDirectory(steamSubExe, ""));

    TEST("file name and directory extraction handle both slash styles");
    const std::string steamBinExe = R"(C:\Steam\bin\steamwebhelper.exe)";
    const std::string playniteMeExe =
        R"(C:\Users\me\AppData\Local\Playnite\Playnite.DesktopApp.exe)";
    const std::string playniteMeDir = R"(C:\Users\me\AppData\Local\Playnite)";
    EXPECT_EQ(std::string(winPathFileName(steamBinExe)), std::string("steamwebhelper.exe"));
    EXPECT_EQ(std::string(winPathFileName("D:/Games/Playnite.FullscreenApp.exe")),
              std::string("Playnite.FullscreenApp.exe"));
    EXPECT_EQ(winPathDirectory(playniteMeExe), playniteMeDir);

    TEST("command line extraction handles quoted paths, bare paths and arguments");
    const std::string quotedCmd =
        R"("C:\Users\alice\AppData\Local\Playnite\Playnite.DesktopApp.exe" --uri "%1")";
    const std::string expectedAlice =
        R"(C:\Users\alice\AppData\Local\Playnite\Playnite.DesktopApp.exe)";
    const std::string bareCmd = R"(D:\Playnite\Playnite.DesktopApp.exe %1)";
    const std::string expectedBare = R"(D:\Playnite\Playnite.DesktopApp.exe)";
    EXPECT_EQ(extractWinExePathFromCommandLine(quotedCmd), expectedAlice);
    EXPECT_EQ(extractWinExePathFromCommandLine(bareCmd), expectedBare);
    EXPECT_EQ(extractWinExePathFromCommandLine("   "), std::string());
}

void testSteamLocalizationParser() {
    TEST("parses webpack JSON.parse single-quoted Steam localization bundles");
    const std::string webpackDe =
        R"((self.webpackChunksteamui=self.webpackChunksteamui||[]).push([[42],{99:e=>{e.exports=JSON.parse('{"Other":"Val","SP_WindowTitle_BigPicture":"Steam Big Picture-Modus","Next":"X"}')}}]);)";
    const auto de = parseSteamBigPictureTitle(webpackDe);
    EXPECT(de.has_value());
    if (de) EXPECT_EQ(*de, std::string("Steam Big Picture-Modus"));

    TEST("decodes UTF-8 unicode escapes and escaped quotes inside webpack bundles");
    const std::string webpackJa =
        R"(e.exports=JSON.parse('{"SP_WindowTitle_BigPicture":"Steam \\u30d3\\u30c3\\u30b0\\u30d4\\u30af\\u30c1\\u30e3"}'))";
    const auto ja = parseSteamBigPictureTitle(webpackJa);
    EXPECT(ja.has_value());
    // \u30d3\u30c3\u30b0\u30d4\u30af\u30c1\u30e3 = ビッグピクチャ in UTF-8
    if (ja) {
        EXPECT_EQ(*ja, std::string("Steam \xE3\x83\x93\xE3\x83\x83\xE3\x82\xB0\xE3\x83\x94"
                                   "\xE3\x82\xAF\xE3\x83\x81\xE3\x83\xA3"));
    }

    TEST("parses plain JSON localization files as well");
    const auto fr =
        parseSteamBigPictureTitle(R"({"SP_WindowTitle_BigPicture": "Mode Big Picture de Steam"})");
    EXPECT(fr.has_value());
    if (fr) EXPECT_EQ(*fr, std::string("Mode Big Picture de Steam"));

    TEST("missing key, empty value or malformed bundle returns nullopt");
    EXPECT(!parseSteamBigPictureTitle(R"({"OtherKey":"Steam Big Picture Mode"})").has_value());
    EXPECT(!parseSteamBigPictureTitle(R"({"SP_WindowTitle_BigPicture":""})").has_value());
    EXPECT(!parseSteamBigPictureTitle(R"({"SP_WindowTitle_BigPicture":"unterminated)").has_value());
    EXPECT(!parseSteamBigPictureTitle("").has_value());
}

void testEmptySnapshotOffersDesktopOnly() {
    TEST("empty snapshot offers Desktop alone and always running");
    WinAppsSnapshot snap;
    HysteresisState hyst;
    const WinAppsEvaluation eval = evaluateWinAppsSnapshot(snap, hyst, 0, true);
    EXPECT_EQ(eval.listed.size(), size_t{1});
    EXPECT_EQ(eval.listed[0].id, std::string(DESKTOP_APP_ID));
    EXPECT_EQ(eval.listed[0].kind, std::string(DESKTOP_APP_ID));
    EXPECT(eval.listed[0].running);

    const WinAppEvaluation* steam = findDetail(eval, STEAM_APP_ID);
    const WinAppEvaluation* playnite = findDetail(eval, PLAYNITE_APP_ID);
    EXPECT(steam != nullptr && !steam->offered && !steam->running);
    EXPECT(playnite != nullptr && !playnite->offered && !playnite->running);
}

void testSteamDetectionMatrix() {
    const WinMonitorInfo primary{{0, 0, 1920, 1080}, true};
    const WinMonitorInfo secondary{{1920, 0, 4480, 1440}, false};
    const WinProcessInfo steamHelper{
        101, R"(C:\Program Files (x86)\Steam\bin\cef\cef.win7x64\steamwebhelper.exe)"};
    const WinProcessInfo rogueHelper{202, R"(D:\OtherFolder\steamwebhelper.exe)"};
    const WinProcessInfo randomGame{303, R"(D:\Games\SomeGame.exe)"};

    struct Row {
        const char* name;
        std::vector<std::string> localizedTitles;
        std::vector<WinWindowInfo> windows;
        bool expectRunning;
        WinMatchReason expectReason;
    };

    const std::vector<Row> rows = {
        {"installed with no windows -> not running", {}, {}, false, WinMatchReason::None},
        {"English title on visible SDL_app owned by Steam helper -> running",
         {},
         {{1, 101, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1280, 720}}},
         true,
         WinMatchReason::WindowTitleMatch},
        {"hidden SDL_app matching English title does not count (D-96 visibility guard)",
         {},
         {{2, 101, "SDL_app", "Steam Big Picture Mode", false, {-32000, -32000, -31000, -31000}}},
         false,
         WinMatchReason::None},
        {"DWM-cloaked SDL_app does not count even when visible flag is true",
         {},
         {{10, 101, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}, true}},
         false,
         WinMatchReason::None},
        {"localized title from Steam localization file matches",
         {"Steam Big Picture-Modus"},
         {{3, 101, "SDL_app", "Steam Big Picture-Modus", true, {0, 0, 1280, 720}}},
         true,
         WinMatchReason::WindowTitleMatch},
        {"SDL_app covering primary monitor matches even with unknown title",
         {},
         {{4, 101, "SDL_app", "Unrecognized Locale Title", true, {0, 0, 1920, 1080}}},
         true,
         WinMatchReason::WindowCoversMonitor},
        {"hidden SDL_app covering secondary monitor does not count",
         {},
         {{5, 101, "SDL_app", "", false, {1922, 2, 4478, 1438}}},
         false,
         WinMatchReason::None},
        {"visible SDL_app covering secondary monitor within tolerance counts",
         {},
         {{11, 101, "SDL_app", "", true, {1922, 2, 4478, 1438}}},
         true,
         WinMatchReason::WindowCoversMonitor},
        {"small helper SDL_app with unrelated title does not match",
         {},
         {{6, 101, "SDL_app", "Steam Overlay", false, {0, 0, 0, 0}}},
         false,
         WinMatchReason::None},
        {"wrong window class does not match even with Big Picture title",
         {},
         {{7, 101, "Chrome_WidgetWin_1", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}}},
         false,
         WinMatchReason::None},
        {"steamwebhelper outside SteamPath is ignored",
         {},
         {{8, 202, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}}},
         false,
         WinMatchReason::None},
        {"unrelated process with SDL_app class and fullscreen rect is ignored",
         {},
         {{9, 303, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}}},
         false,
         WinMatchReason::None},
    };

    for (const Row& row : rows) {
        TEST(std::string("Steam table: ") + row.name);
        WinAppsSnapshot snap;
        snap.installedProducts.push_back(makeSteamProduct(row.localizedTitles));
        snap.processes = {steamHelper, rogueHelper, randomGame};
        snap.monitors = {primary, secondary};
        snap.topLevelWindows = row.windows;

        HysteresisState hyst;
        const WinAppsEvaluation eval = evaluateWinAppsSnapshot(snap, hyst, 1000, true);
        const WinAppEvaluation* steam = findDetail(eval, STEAM_APP_ID);
        EXPECT(steam != nullptr);
        if (steam != nullptr) {
            EXPECT(steam->offered);
            EXPECT_EQ(steam->rawRunning, row.expectRunning);
            EXPECT_EQ(steam->running, row.expectRunning);
            EXPECT_EQ(static_cast<int>(steam->matchReason), static_cast<int>(row.expectReason));
        }
        const FoundApp* listed = findListed(eval, STEAM_APP_ID);
        EXPECT(listed != nullptr && listed->running == row.expectRunning);
    }
}

void testSteamHysteresis() {
    TEST("Steam enter hysteresis holds off for 750 ms and resets on transient drop");
    HysteresisState hyst;
    EXPECT(!stepHysteresis(hyst, true, 1000, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT_EQ(hysteresisNextTransitionMs(hyst, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS)
                  .value_or(-1),
              int64_t{1750});
    EXPECT(!stepHysteresis(hyst, true, 1749, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    // Transient false resets the enter timer.
    EXPECT(
        !stepHysteresis(hyst, false, 1749, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(!hysteresisNextTransitionMs(hyst, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS)
                .has_value());
    EXPECT(!stepHysteresis(hyst, true, 2000, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(!stepHysteresis(hyst, true, 2749, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(stepHysteresis(hyst, true, 2750, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(hyst.confirmed);

    TEST("Steam leave hysteresis holds running for 2500 ms and cancels if window returns");
    EXPECT(
        stepHysteresis(hyst, false, 10000, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT_EQ(hysteresisNextTransitionMs(hyst, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS)
                  .value_or(-1),
              int64_t{12500});
    EXPECT(
        stepHysteresis(hyst, false, 12499, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    // Window returns before 2.5 s -> stays confirmed running with no pending exit.
    EXPECT(stepHysteresis(hyst, true, 12499, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(!hysteresisNextTransitionMs(hyst, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS)
                .has_value());
    // Now genuinely exits for 2.5 s.
    EXPECT(
        stepHysteresis(hyst, false, 20000, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(
        !stepHysteresis(hyst, false, 22500, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS));
    EXPECT(!hyst.confirmed);
}

void testPlayniteAndConcurrentApps() {
    TEST("Playnite Desktop alone is offered but not reported running as Fullscreen");
    WinAppsSnapshot snap;
    snap.installedProducts.push_back(makePlayniteProduct(WinInstallSource::DefaultLocalAppData));
    snap.processes.push_back(
        {401, R"(C:\Users\alice\AppData\Local\Playnite\Playnite.DesktopApp.exe)"});
    HysteresisState hyst;
    const WinAppsEvaluation desktopOnly = evaluateWinAppsSnapshot(snap, hyst, 0, true);
    const WinAppEvaluation* pDesktop = findDetail(desktopOnly, PLAYNITE_APP_ID);
    EXPECT(pDesktop != nullptr && pDesktop->offered && !pDesktop->running);

    TEST("Playnite Fullscreen and Steam Big Picture can run concurrently alongside Desktop");
    snap.installedProducts.push_back(makeSteamProduct());
    snap.monitors.push_back({{0, 0, 1920, 1080}, true});
    snap.processes.push_back({101, R"(C:\Program Files (x86)\Steam\bin\cef\steamwebhelper.exe)"});
    snap.processes.push_back(
        {402, R"(C:\Users\alice\AppData\Local\Playnite\Playnite.FullscreenApp.exe)"});
    snap.topLevelWindows.push_back(
        {55, 101, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}});

    const WinAppsEvaluation both = evaluateWinAppsSnapshot(snap, hyst, 5000, true);
    EXPECT_EQ(both.listed.size(), size_t{3});
    // Canonical order: Desktop, Steam Big Picture, Playnite (matches LOOKED_FOR_APPS).
    EXPECT_EQ(both.listed[0].id, std::string(DESKTOP_APP_ID));
    EXPECT_EQ(both.listed[1].id, std::string(STEAM_APP_ID));
    EXPECT_EQ(both.listed[2].id, std::string(PLAYNITE_APP_ID));
    EXPECT(both.listed[0].running && both.listed[1].running && both.listed[2].running);

    const WinAppEvaluation* pFull = findDetail(both, PLAYNITE_APP_ID);
    EXPECT(pFull != nullptr && pFull->matchReason == WinMatchReason::ProcessRunning &&
           pFull->matchedPid == 402U);
}

void testClosingHysteresisAndProcessTargetSafety() {
    TEST("closingSteam shortens Steam leave hysteresis to 500 ms");
    WinAppsSnapshot openSnap;
    openSnap.installedProducts.push_back(makeSteamProduct());
    openSnap.monitors.push_back({{0, 0, 1920, 1080}, true});
    openSnap.processes.push_back(
        {101, R"(C:\Program Files (x86)\Steam\bin\cef\steamwebhelper.exe)"});
    openSnap.topLevelWindows.push_back(
        {1, 101, "SDL_app", "Steam Big Picture Mode", true, {0, 0, 1920, 1080}});

    HysteresisState hyst;
    EXPECT(findListed(evaluateWinAppsSnapshot(openSnap, hyst, 1000, true), STEAM_APP_ID)->running);

    WinAppsSnapshot closedSnap = openSnap;
    closedSnap.topLevelWindows[0].visible = false;
    EXPECT(findListed(evaluateWinAppsSnapshot(closedSnap, hyst, 2000, false, true), STEAM_APP_ID)
               ->running);
    EXPECT(findListed(evaluateWinAppsSnapshot(closedSnap, hyst, 2499, false, true), STEAM_APP_ID)
               ->running);
    EXPECT(!findListed(evaluateWinAppsSnapshot(closedSnap, hyst, 2500, false, true), STEAM_APP_ID)
                ->running);

    TEST("isWinProcessTargetSafe and winProcessIdentityMatches enforce denylist, dir, and times");
    const std::string steamDir = R"(C:\Program Files (x86)\Steam)";
    const WinProcessIdentity helper{444, 99887766ULL,
                                    R"(C:\Program Files (x86)\Steam\bin\cef\steamwebhelper.exe)"};
    EXPECT(isWinProcessTargetSafe(helper, 999, STEAM_HELPER_EXE, steamDir));
    EXPECT(!isWinProcessTargetSafe(helper, 444, STEAM_HELPER_EXE, steamDir));
    EXPECT(!isWinProcessTargetSafe({444, 99887766ULL, R"(D:\Other\steamwebhelper.exe)"}, 999,
                                   STEAM_HELPER_EXE, steamDir));
    EXPECT(!isWinProcessTargetSafe({500, 12345ULL, R"(C:\Windows\explorer.exe)"}, 999,
                                   "explorer.exe", {}));
    EXPECT(!isWinProcessTargetSafe({501, 12345ULL, R"(C:\Windows\System32\dwm.exe)"}, 999,
                                   "dwm.exe", {}));
    EXPECT(!isWinProcessTargetSafe({502, 12345ULL, R"(C:\Program Files\Satellite\satellite.exe)"},
                                   999, "satellite.exe", {}));

    const WinProcessIdentity reused{444, 99887799ULL,
                                    R"(C:\Program Files (x86)\Steam\bin\cef\steamwebhelper.exe)"};
    EXPECT(winProcessIdentityMatches(helper, helper));
    EXPECT(!winProcessIdentityMatches(helper, reused));
    EXPECT(!winProcessIdentityMatches(WinProcessIdentity{444, 0ULL, helper.imagePath}, helper));
}

} // namespace

int main() {
    return satellite::test::runMain("win_apps_decision", [] {
        testPathHelpers();
        testSteamLocalizationParser();
        testEmptySnapshotOffersDesktopOnly();
        testSteamDetectionMatrix();
        testSteamHysteresis();
        testPlayniteAndConcurrentApps();
        testClosingHysteresisAndProcessTargetSafety();
    });
}
