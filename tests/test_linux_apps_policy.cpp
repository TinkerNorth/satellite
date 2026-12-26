// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure policy tests for Linux Steam Big Picture discovery, AppImage environment
// scrubbing, and /proc process detection.
#include "core/screen/linux_apps_policy.h"
#include "test_util.h"

#include <string>
#include <utility>
#include <vector>

using namespace satellite::screen;

namespace {

void testSteamInstallPriority() {
    TEST("SteamOS / Gamescope wins when present");
    LinuxSteamProbe probe;
    probe.isSteamOs = true;
    probe.hasGamescopeDisplay = true;
    probe.nativeSteamBinary = "/usr/bin/steam";
    probe.hasFlatpakBinary = true;
    probe.hasFlatpakSteam = true;
    probe.snapSteamBinary = "/snap/bin/steam";
    const LinuxSteamPlan deck = planLinuxSteam(probe);
    EXPECT(deck.kind == LinuxSteamInstallKind::SteamOsGamescope);
    EXPECT_EQ(deck.launchBigPicture.program, std::string("/usr/bin/steam"));
    EXPECT(!deck.closeBigPicture.args.empty());
    if (!deck.closeBigPicture.args.empty()) {
        EXPECT_EQ(deck.closeBigPicture.args.back(), std::string("steam://close/bigpicture"));
    }

    TEST("Native Steam wins over Flatpak and Snap on desktop Linux");
    probe.isSteamOs = false;
    probe.hasGamescopeDisplay = false;
    const LinuxSteamPlan native = planLinuxSteam(probe);
    EXPECT(native.kind == LinuxSteamInstallKind::Native);
    EXPECT_EQ(native.launchBigPicture.program, std::string("/usr/bin/steam"));
    EXPECT(native.launchBigPicture.args.size() >= 2);
    if (native.launchBigPicture.args.size() >= 2) {
        EXPECT_EQ(native.launchBigPicture.args[1], std::string("-gamepadui"));
    }
    EXPECT(!native.bringForwardBigPicture.args.empty());
    if (!native.bringForwardBigPicture.args.empty()) {
        EXPECT_EQ(native.bringForwardBigPicture.args.back(),
                  std::string("steam://open/bigpicture"));
    }
    EXPECT(!native.closeBigPicture.args.empty());
    if (!native.closeBigPicture.args.empty()) {
        EXPECT_EQ(native.closeBigPicture.args.back(), std::string("steam://close/bigpicture"));
    }

    TEST("Flatpak Steam is used when native Steam is absent");
    probe.nativeSteamBinary.clear();
    const LinuxSteamPlan flatpak = planLinuxSteam(probe);
    EXPECT(flatpak.kind == LinuxSteamInstallKind::Flatpak);
    EXPECT_EQ(flatpak.launchBigPicture.program, std::string("flatpak"));
    EXPECT_EQ(
        flatpak.launchBigPicture.args,
        (std::vector<std::string>{"flatpak", "run", "com.valvesoftware.Steam", "-gamepadui"}));
    EXPECT_EQ(flatpak.closeBigPicture.args,
              (std::vector<std::string>{"flatpak", "run", "com.valvesoftware.Steam",
                                        "steam://close/bigpicture"}));
    EXPECT_EQ(flatpak.forceKillCommand.program, std::string("flatpak"));
    EXPECT_EQ(flatpak.forceKillCommand.args,
              (std::vector<std::string>{"flatpak", "kill", "com.valvesoftware.Steam"}));

    TEST("Snap Steam is used when native and Flatpak are absent");
    probe.hasFlatpakSteam = false;
    const LinuxSteamPlan snap = planLinuxSteam(probe);
    EXPECT(snap.kind == LinuxSteamInstallKind::Snap);
    EXPECT_EQ(snap.launchBigPicture.program, std::string("/snap/bin/steam"));

    TEST("No Steam installed yields None");
    probe.snapSteamBinary.clear();
    EXPECT(planLinuxSteam(probe).kind == LinuxSteamInstallKind::None);
}

void testAppImageEnvScrubbing() {
    TEST("scrubAppImageEnvironment strips APPDIR, APPIMAGE, and mount-scoped LD_LIBRARY_PATH");
    const std::vector<std::pair<std::string, std::string>> dirty = {
        {"HOME", "/home/alice"},
        {"DISPLAY", ":0"},
        {"APPIMAGE", "/home/alice/Satellite.AppImage"},
        {"APPDIR", "/tmp/.mount_SatellXYZ"},
        {"ARGV0", "/home/alice/Satellite.AppImage"},
        {"OWD", "/home/alice"},
        {"LD_LIBRARY_PATH", "/tmp/.mount_SatellXYZ/usr/lib:/usr/local/lib"},
        {"QT_PLUGIN_PATH", "/tmp/.mount_SatellXYZ/usr/plugins"},
        {"GSETTINGS_SCHEMA_DIR", "/tmp/.mount_SatellXYZ/usr/share/glib-2.0/schemas"},
        {"WAYLAND_DISPLAY", "wayland-0"},
    };
    const auto cleaned = scrubAppImageEnvironment(dirty);
    const auto findVal = [&cleaned](std::string_view key) -> std::optional<std::string> {
        for (const auto& [k, v] : cleaned) {
            if (k == key) return v;
        }
        return std::nullopt;
    };
    EXPECT(findVal("HOME") == std::string("/home/alice"));
    EXPECT(findVal("DISPLAY") == std::string(":0"));
    EXPECT(findVal("WAYLAND_DISPLAY") == std::string("wayland-0"));
    EXPECT(!findVal("APPIMAGE").has_value());
    EXPECT(!findVal("APPDIR").has_value());
    EXPECT(!findVal("ARGV0").has_value());
    EXPECT(!findVal("OWD").has_value());
    EXPECT(!findVal("QT_PLUGIN_PATH").has_value());
    EXPECT(!findVal("GSETTINGS_SCHEMA_DIR").has_value());
    EXPECT(findVal("LD_LIBRARY_PATH") == std::string("/usr/local/lib"));

    TEST("scrubAppImageEnvironment removes LD_LIBRARY_PATH completely when only AppImage paths "
         "were present");
    const std::vector<std::pair<std::string, std::string>> onlyMount = {
        {"APPDIR", "/tmp/.mount_Sat123"},
        {"LD_LIBRARY_PATH", "/tmp/.mount_Sat123/usr/lib:/tmp/.mount_Sat123/lib"},
    };
    const auto cleanedMount = scrubAppImageEnvironment(onlyMount);
    EXPECT(cleanedMount.empty());

    TEST("Non-AppImage environment is left untouched");
    const std::vector<std::pair<std::string, std::string>> nativeEnv = {
        {"HOME", "/home/alice"},
        {"LD_LIBRARY_PATH", "/opt/custom/lib"},
    };
    EXPECT(scrubAppImageEnvironment(nativeEnv) == nativeEnv);
}

void testProcDetection() {
    TEST("parseProcCmdline splits NUL-separated tokens cleanly");
    const std::string raw = std::string("/usr/bin/steam") + '\0' + "-gamepadui" + '\0';
    EXPECT(parseProcCmdline(raw) == (std::vector<std::string>{"/usr/bin/steam", "-gamepadui"}));

    TEST("isSteamBigPictureRunning detects -gamepadui, -tenfoot, and gamescope-session");
    EXPECT(!isSteamBigPictureRunning(
        {{100, "bash", {"/bin/bash"}}, {200, "steam", {"/usr/bin/steam"}}}));
    EXPECT(isSteamBigPictureRunning({{200, "steam", {"/usr/bin/steam", "-gamepadui"}},
                                     {201, "steamwebhelper", {"steamwebhelper"}}}));
    EXPECT(isSteamBigPictureRunning(
        {{300,
          "steamwebhelper",
          {"/home/a/.local/share/Steam/ubuntu12_64/steamwebhelper", "-tenfoot"}}}));
    EXPECT(isSteamBigPictureRunning({{400, "gamescope-sessi", {"/usr/bin/gamescope-session"}}}));

    TEST("findSteamProcessPid returns the steam process PID when running");
    EXPECT(findSteamProcessPid({{100, "bash", {"bash"}}}) == std::nullopt);
    EXPECT(findSteamProcessPid({{100, "bash", {"bash"}}, {555, "steam", {"/usr/bin/steam"}}}) ==
           std::optional<int>(555));

    TEST("parseProcStatStartTime and parseProcStatPpid handle spaces and parens in comm");
    const std::string statLine =
        "1234 (steam (beta) ui) S 987 1234 1234 0 -1 4194304 100 0 0 0 5 2 0 0 20 0 4 0 55667788 "
        "123456 100";
    EXPECT(parseProcStatPpid(statLine) == std::optional<int>(987));
    EXPECT(parseProcStatStartTime(statLine) == std::optional<uint64_t>(55667788ULL));
    EXPECT(!parseProcStatStartTime("bad stat line").has_value());

    TEST("immutable -gamepadui cmdline does NOT keep running=true when X11 BP window is closed");
    LinuxSteamRuntimeSnapshot snap;
    snap.processes = {{200, "steam", {"/usr/bin/steam", "-gamepadui"}, 1001ULL, 1},
                      {201, "steamwebhelper", {"steamwebhelper"}, 1002ULL, 200}};
    snap.windowProbeAvailable = true;
    // Desktop Steam window only — Big Picture window closed.
    snap.windows = {{"Steam", "steamwebhelper", 201, true}};
    EXPECT(!evaluateLinuxSteamRunning(snap));

    // Unmapped/withdrawn Big Picture window does not count as running.
    snap.windows.push_back({"Steam Big Picture Mode", "SDL_app", 201, false});
    EXPECT(!evaluateLinuxSteamRunning(snap));

    // Mapped Big Picture window reports running=true.
    snap.windows.back().mapped = true;
    EXPECT(evaluateLinuxSteamRunning(snap));

    TEST("without X11 window probe, bigPictureClosedSignal prevents immutable parent cmdline pin");
    snap.windowProbeAvailable = false;
    snap.windows.clear();
    snap.bigPictureClosedSignal = true;
    EXPECT(!evaluateLinuxSteamRunning(snap));
    // A live steamwebhelper explicitly carrying -gamepadui still counts.
    snap.processes[1].argv.push_back("-gamepadui");
    EXPECT(evaluateLinuxSteamRunning(snap));

    TEST("findSteamCloseTargets honors OS-shell denylist, PID 1, self, and gamescope-session");
    const std::vector<LinuxProcEntry> mixed = {
        {1, "systemd", {"/sbin/init"}, 1ULL, 0},
        {50, "kwin_wayland", {"/usr/bin/kwin_wayland"}, 10ULL, 1},
        {51, "gnome-shell", {"/usr/bin/gnome-shell"}, 11ULL, 1},
        {52, "sway", {"/usr/bin/sway"}, 12ULL, 1},
        {53, "Hyprland", {"/usr/bin/Hyprland"}, 13ULL, 1},
        {54, "Xorg", {"/usr/lib/Xorg"}, 14ULL, 1},
        {55, "satellite", {"/usr/bin/satellite"}, 15ULL, 1},
        {60, "gamescope-sessi", {"/usr/bin/gamescope-session"}, 16ULL, 1},
        {200, "steam", {"/usr/bin/steam", "-gamepadui"}, 1001ULL, 1},
        {201, "steamwebhelper", {"steamwebhelper"}, 1002ULL, 200},
        {202, "reaper", {"reaper", "SteamLaunch"}, 1003ULL, 200},
    };
    const auto desktopTargets = findSteamCloseTargets(mixed, 55, false);
    EXPECT_EQ(desktopTargets.size(), size_t{3});
    EXPECT_EQ(desktopTargets[0].pid, 200);
    EXPECT_EQ(desktopTargets[1].pid, 201);
    EXPECT_EQ(desktopTargets[2].pid, 202);

    // Under SteamOS Gamescope Gaming Mode, NEVER kill steam or gamescope-session; only reaper
    // games.
    const auto deckTargets = findSteamCloseTargets(mixed, 55, true);
    EXPECT_EQ(deckTargets.size(), size_t{1});
    EXPECT_EQ(deckTargets[0].pid, 202);
    EXPECT_EQ(deckTargets[0].comm, std::string("reaper"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_apps_policy", [] {
        testSteamInstallPriority();
        testAppImageEnvScrubbing();
        testProcDetection();
    });
}
