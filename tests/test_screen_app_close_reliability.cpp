// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure D-96 app close reliability suite: OS-shell/Desktop/Satellite denylist,
// `?force=` parsing, macOS Big Picture window detection, and ScreenDomain's
// closeState (`none` -> `closing` -> `stillRunning` -> `?force=true` -> exit)
// and Leave-stream preservation invariants.
#include "core/screen/app_close_policy.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_projections.h"
#include "test_util.h"

#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

constexpr DeviceRef PHONE = 11;
constexpr DeviceRef TV = 22;
constexpr AppRef STEAM = 1;
constexpr AppRef PLAYNITE = 2;
constexpr uint64_t SECOND = 1'000'000;

HostScreen host1080() {
    HostScreen host;
    host.width = 1920;
    host.height = 1080;
    host.refreshHz = 60;
    host.encoderCount = 1;
    host.encoders[0] = {VideoCodec::H264, 4096, 4096};
    host.hasAes = true;
    return host;
}

ViewerDescriptor makeViewer(uint16_t port = 5000) {
    ViewerDescriptor v;
    v.port = port;
    v.videoCount = 1;
    v.video[0] = {VideoCodec::H264, 1920, 1080, 60};
    v.displayWidth = 1920;
    v.displayHeight = 1080;
    v.displayRefreshHz = 60;
    v.maxAudioChannels = 2;
    v.runsAes256Gcm = true;
    return v;
}

void testOsShellDenylist() {
    TEST("every required Desktop, OS-shell, compositor, and Satellite entry is denylisted");
    const std::vector<std::string> deniedProcesses = {
        "desktop",
        "DESKTOP",
        "explorer.exe",
        R"(C:\Windows\Explorer.EXE)",
        "dwm.exe",
        "csrss.exe",
        "winlogon.exe",
        "svchost.exe",
        "Finder",
        "/System/Library/CoreServices/Finder.app",
        "Dock",
        "WindowServer",
        "loginwindow",
        "systemd",
        "/sbin/init",
        "kwin_wayland",
        "kwin_x11",
        "gnome-shell",
        "mutter",
        "plasmashell",
        "sway",
        "Hyprland",
        "Xorg",
        "Xwayland",
        "gamescope-session",
        "gamescope-sessi",
        "satellite",
        "satellite.exe",
        R"(C:\Program Files\Satellite\satellite.exe)",
    };
    for (const std::string& entry : deniedProcesses) {
        EXPECT_TELLING(isProcessNameDenylisted(entry), entry);
        EXPECT_TELLING(!isProcessKillSafe(4242, 9999, entry), entry);
    }

    TEST("denylisted app IDs and bundle IDs are rejected even with dev: prefix");
    EXPECT(isAppIdDenylisted("desktop"));
    EXPECT(isAppIdDenylisted("DESKTOP"));
    EXPECT(isAppIdDenylisted(""));
    EXPECT(isAppIdDenylisted("explorer.exe"));
    EXPECT(isAppIdDenylisted("dev:com.apple.finder"));
    EXPECT(isAppIdDenylisted("dev:com.apple.dock"));
    EXPECT(isAppIdDenylisted("dev:com.tinkernorth.satellite"));
    EXPECT(!isAppIdDenylisted("steamBigPicture"));
    EXPECT(!isAppIdDenylisted("playnite"));
    EXPECT(!isAppIdDenylisted("dev:com.example.game"));

    EXPECT(isBundleIdDenylisted("com.apple.finder"));
    EXPECT(isBundleIdDenylisted("com.apple.dock"));
    EXPECT(isBundleIdDenylisted("com.apple.loginwindow"));
    EXPECT(isBundleIdDenylisted("com.tinkernorth.satellite"));
    EXPECT(!isBundleIdDenylisted("com.valvesoftware.steam"));

    TEST("isProcessKillSafe always refuses PID <= 1, self PID, and empty targets");
    EXPECT(!isProcessKillSafe(0, 500, "steam"));
    EXPECT(!isProcessKillSafe(1, 500, "steam"));
    EXPECT(!isProcessKillSafe(-1, 500, "steam"));
    EXPECT(!isProcessKillSafe(500, 500, "steam"));
    EXPECT(!isProcessKillSafe(600, 500, "", ""));
    EXPECT(isProcessKillSafe(600, 500, "steamwebhelper.exe"));
    EXPECT(isProcessKillSafe(601, 500, "Playnite.FullscreenApp.exe"));
    EXPECT(isProcessKillSafe(602, 500, "Steam", "com.valvesoftware.steam"));
    EXPECT(!isProcessKillSafe(603, 500, "NotFinder", "com.apple.finder"));
}

void testForceQueryParamParsing() {
    TEST("parseForceQueryParam accepts true/1 case-insensitively and rejects other values");
    EXPECT(parseForceQueryParam("true"));
    EXPECT(parseForceQueryParam("TRUE"));
    EXPECT(parseForceQueryParam("True"));
    EXPECT(parseForceQueryParam("1"));
    EXPECT(parseForceQueryParam(" true "));
    EXPECT(!parseForceQueryParam("false"));
    EXPECT(!parseForceQueryParam("0"));
    EXPECT(!parseForceQueryParam(""));
    EXPECT(!parseForceQueryParam("yes"));
    EXPECT(!parseForceQueryParam("2"));
}

void testMacBigPictureWindowDetection() {
    TEST("Desktop Steam alone does NOT report Steam Big Picture running on macOS");
    const std::vector<int32_t> steamPids = {420, 421};
    const std::vector<MacWindowInfo> desktopSteamOnly = {
        {420, "Steam", "Steam", 0, true, 1200.0, 800.0, 2560.0, 1440.0},
        {421, "steamwebhelper", "Friends List", 0, true, 320.0, 600.0, 2560.0, 1440.0},
    };
    EXPECT(!isMacSteamBigPictureRunning(true, true, desktopSteamOnly, steamPids));
    EXPECT(!isMacSteamBigPictureRunning(false, true, desktopSteamOnly, steamPids));

    TEST("visible on-screen Big Picture window reports running=true; hidden/off-layer does not");
    std::vector<MacWindowInfo> withBp = desktopSteamOnly;
    withBp.push_back({421, "steamwebhelper", "Steam Big Picture Mode", 0, false, 1920.0, 1080.0,
                      1920.0, 1080.0});
    EXPECT(!isMacSteamBigPictureRunning(true, true, withBp, steamPids));

    withBp.back().onScreen = true;
    withBp.back().layer = 25; // status/overlay layer, not app window
    EXPECT(!isMacSteamBigPictureRunning(true, true, withBp, steamPids));

    withBp.back().layer = 0;
    EXPECT(isMacSteamBigPictureRunning(true, true, withBp, steamPids));

    TEST("when kCGWindowName is empty (pre-permission), full-display Steam window matches");
    const std::vector<MacWindowInfo> untitledFullscreen = {
        {421, "steamwebhelper", "", 0, true, 1920.0, 1080.0, 1920.0, 1080.0},
    };
    EXPECT(isMacSteamBigPictureRunning(true, true, untitledFullscreen, steamPids));
    const std::vector<MacWindowInfo> untitledSmall = {
        {421, "steamwebhelper", "", 0, true, 1024.0, 768.0, 1920.0, 1080.0},
    };
    EXPECT(!isMacSteamBigPictureRunning(true, true, untitledSmall, steamPids));
}

void testCloseStateMachineAndLeaveStream() {
    TEST("full close lifecycle: graceful -> closing -> 8s stillRunning -> force=true -> exit");
    ScreenEpoch epoch{1};
    ScreenDomain domain(epoch);
    domain.setOnGameExit(OnGameExit::Stop);
    AppPresences present{};
    present[DESKTOP_APP] = {true, true};
    present[STEAM] = {true, true};
    present[PLAYNITE] = {true, true};
    (void)domain.onAppsUpdated(present);
    const HostScreen host = host1080();
    (void)domain.onHostScreenChanged(host, host, 100);
    (void)domain.onHostSoundAvailabilityChanged(true);

    ScreenPut playSteam;
    playSteam.app = STEAM;
    playSteam.video = PictureTarget::Self;
    playSteam.audio = SoundTarget::Picture;
    playSteam.viewer = makeViewer();
    EXPECT(
        domain.cmdLegacyPut(PHONE, "phone", "Phone", DeviceRole::Admin, playSteam, 101, 1 * SECOND)
            .result == PutResult::Ok);
    EXPECT(projectLegacyScreenView(domain, PHONE).closeState[STEAM] == AppCloseState::None);

    // 1. Desktop ALWAYS refuses even with force=true.
    EXPECT(domain.cmdCloseApp(PHONE, DeviceRole::Admin, DESKTOP_APP, 2 * SECOND, false).result ==
           DomainCloseResult::NotClosable);
    EXPECT(domain.cmdCloseApp(PHONE, DeviceRole::Admin, DESKTOP_APP, 2 * SECOND, true).result ==
           DomainCloseResult::NotClosable);

    // 2. Leave stream (`video: None`) stops viewing without closing the running app.
    ScreenPut leave;
    leave.video = PictureTarget::None;
    const auto left =
        domain.cmdLegacyPut(PHONE, "phone", "Phone", DeviceRole::Admin, leave, 102, 3 * SECOND);
    EXPECT(left.result == PutResult::Ok);
    const ScreenView afterLeave = projectLegacyScreenView(domain, PHONE);
    EXPECT(afterLeave.video == Where::None);
    EXPECT(afterLeave.app == STEAM);
    EXPECT(afterLeave.apps[STEAM].running);
    EXPECT(afterLeave.closeState[STEAM] == AppCloseState::None);
    for (const DomainEffect& eff : left.effects) {
        EXPECT(eff.kind != DomainEffectKind::AskAppToClose &&
               eff.kind != DomainEffectKind::CancelAppStart);
    }

    // Re-attach viewer to observe close.
    EXPECT(
        domain.cmdLegacyPut(TV, "tv", "TV", DeviceRole::Admin, playSteam, 103, 4 * SECOND).result ==
        PutResult::Ok);

    // 3. Graceful close enters `Closing` for 8 s.
    const auto graceful = domain.cmdCloseApp(TV, DeviceRole::Admin, STEAM, 5 * SECOND, false);
    EXPECT(graceful.result == DomainCloseResult::Ok);
    EXPECT_EQ(graceful.effects.size(), size_t{1});
    EXPECT(graceful.effects[0].kind == DomainEffectKind::AskAppToClose &&
           !graceful.effects[0].force);
    EXPECT(projectLegacyScreenView(domain, TV).closing[STEAM]);
    EXPECT(projectLegacyScreenView(domain, TV).closeState[STEAM] == AppCloseState::Closing);

    // 4. After 8 s still alive -> transitions to `StillRunning`.
    (void)domain.onTick(13 * SECOND);
    EXPECT(!projectLegacyScreenView(domain, TV).closing[STEAM]);
    EXPECT(projectLegacyScreenView(domain, TV).closeState[STEAM] == AppCloseState::StillRunning);

    // 5. Escalate with `force=true` -> back to `Closing` with `effect.force == true`.
    const auto forced = domain.cmdCloseApp(TV, DeviceRole::Admin, STEAM, 14 * SECOND, true);
    EXPECT(forced.result == DomainCloseResult::Ok);
    EXPECT_EQ(forced.effects.size(), size_t{1});
    EXPECT(forced.effects[0].kind == DomainEffectKind::AskAppToClose && forced.effects[0].force);
    EXPECT(projectLegacyScreenView(domain, TV).closeState[STEAM] == AppCloseState::Closing);

    // 6. Immediate refusal moves `Closing` -> `StillRunning` without waiting 8 s.
    (void)domain.onAppCloseRefused(STEAM);
    EXPECT(!projectLegacyScreenView(domain, TV).closing[STEAM]);
    EXPECT(projectLegacyScreenView(domain, TV).closeState[STEAM] == AppCloseState::StillRunning);

    // 7. When the app actually exits -> clears `running=false, closeState=None` and ends stream
    // with clean `AppExited`.
    present[STEAM].running = false;
    const DomainEffects exited = domain.onAppsUpdated(present);
    const ScreenView endedView = projectLegacyScreenView(domain, TV);
    EXPECT(!endedView.apps[STEAM].running);
    EXPECT(!endedView.closing[STEAM]);
    EXPECT(endedView.closeState[STEAM] == AppCloseState::None);
    EXPECT(!endedView.app.has_value());
    EXPECT(endedView.ended && endedView.ended->reason == EndReason::AppExited);
    EXPECT(!exited.empty() && exited[0].kind == DomainEffectKind::CloseNativeLane &&
           exited[0].reason == EndReason::AppExited);
}

} // namespace

int main() {
    return satellite::test::runMain("test_screen_app_close_reliability", [] {
        testOsShellDenylist();
        testForceQueryParamParsing();
        testMacBigPictureWindowDetection();
        testCloseStateMachineAndLeaveStream();
    });
}
