// SPDX-License-Identifier: LGPL-3.0-or-later

// Unit tests covering Protocol 7 wire/media/audio extensions, latency-law
// bitrate hysteresis, USB HID keymaps, Steam VDF/ACF & launcher library
// parsers, 30-entry OS-shell + Steam-core denylist, ScreenDomain 5 s
// launcher-handoff grace & onGameExit modes, and SteamOS Gamescope policy.
#include "adapters/screen/pc_sound_encoder.h"
#include "core/hid_key_map.h"
#include "core/screen/app_close_policy.h"
#include "core/screen/bitrate_reconfig.h"
#include "core/screen/linux_vdisplay_policy.h"
#include "core/screen/media_wire.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_projections.h"
#include "core/screen/steam_vdf.h"
#include "core/screen/stream_params.h"
#include "core/types.h"
#include "core/wire_message.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace satellite;
using namespace satellite::screen;

namespace {

void testSteamVdfAndLauncherParsers() {
    TEST("parseSteamLibraryFolders: parses modern nested libraryfolders.vdf and deduplicates");
    const std::string modernVdf = R"(
"libraryfolders"
{
    "0"
    {
        "path"      "/home/deck/.local/share/Steam"
        "label"     ""
        "apps"
        {
            "1245620"   "60000000000"
        }
    }
    "1"
    {
        "path"      "/run/media/mmcblk0p1/SteamLibrary"
    }
    "2"
    {
        "path"      "/home/deck/.local/share/Steam"
    }
}
)";
    const auto roots = parseSteamLibraryFolders(modernVdf);
    EXPECT_EQ(roots.size(), size_t{2});
    if (roots.size() == 2) {
        EXPECT_EQ(roots[0], std::string("/home/deck/.local/share/Steam"));
        EXPECT_EQ(roots[1], std::string("/run/media/mmcblk0p1/SteamLibrary"));
    }

    TEST("parseSteamLibraryFolders: parses legacy flat libraryfolders.vdf");
    const std::string legacyVdf = R"(
"LibraryFolders"
{
    "TimeNextStatsReport" "1700000000"
    "1" "D:\\SteamLibrary"
}
)";
    const auto legacyRoots = parseSteamLibraryFolders(legacyVdf);
    EXPECT_EQ(legacyRoots.size(), size_t{1});
    if (legacyRoots.size() == 1) EXPECT_EQ(legacyRoots[0], std::string("D:\\SteamLibrary"));

    TEST("parseSteamAppManifest: extracts appid, name, installdir, stateFlags, lastPlayed");
    const std::string acf = R"(
"AppState"
{
    "appid"         "1245620"
    "name"          "ELDEN RING"
    "StateFlags"    "4"
    "installdir"    "ELDEN RING"
    "LastPlayed"    "1712345678"
    "SizeOnDisk"    "65432100000"
}
)";
    const auto manifest = parseSteamAppManifest(acf);
    EXPECT(manifest.has_value());
    if (manifest) {
        EXPECT_EQ(manifest->appId, uint64_t{1245620});
        EXPECT_EQ(manifest->name, std::string("ELDEN RING"));
        EXPECT_EQ(manifest->installDir, std::string("ELDEN RING"));
        EXPECT(manifest->fullyInstalled());
        EXPECT_EQ(manifest->lastPlayed, uint64_t{1712345678});
        EXPECT_EQ(manifest->sizeOnDisk, uint64_t{65432100000});
    }

    TEST("isSteamToolOrRuntime: filters Proton, Steam Linux Runtime, Redist, Soundtracks");
    EXPECT(isSteamToolOrRuntime(228980, "Steamworks Common Redistributables"));
    EXPECT(isSteamToolOrRuntime(1628350, "Steam Linux Runtime 3.0 (sniper)"));
    EXPECT(isSteamToolOrRuntime(1493710, "Proton Experimental"));
    EXPECT(isSteamToolOrRuntime(999999, "Hades Original Soundtrack"));
    EXPECT(!isSteamToolOrRuntime(1245620, "ELDEN RING", "ELDEN RING"));
    EXPECT(!isSteamToolOrRuntime(1145360, "Hades", "Hades"));

    TEST("steamArtCandidateRelativePaths: offline capsule/hero/icon candidates");
    const auto cap = steamArtCandidateRelativePaths(1245620, "capsule");
    EXPECT(!cap.empty());
    EXPECT(cap[0].find("1245620") != std::string::npos);
    const auto hero = steamArtCandidateRelativePaths(1245620, "hero");
    EXPECT(!hero.empty());
    const auto icon = steamArtCandidateRelativePaths(1245620, "icon");
    EXPECT(!icon.empty());

    TEST("parseSteamAppIdString & parseProcEnvironSteamAppId: parse steam:<id> and /proc environ");
    EXPECT(parseSteamAppIdString("steam:1245620") == std::optional<uint64_t>{1245620});
    EXPECT(!parseSteamAppIdString("desktop").has_value());
    EXPECT(!parseSteamAppIdString("steam:0").has_value());
    const std::string env = std::string("PATH=/usr/bin") + '\0' + "SteamAppId=1145360" + '\0' +
                            "HOME=/home/deck" + '\0';
    EXPECT(parseProcEnvironSteamAppId(env) == std::optional<uint64_t>{1145360});
    const std::string envZero = std::string("SteamAppId=0") + '\0' + "SteamGameId=1245620" + '\0';
    EXPECT(parseProcEnvironSteamAppId(envZero) == std::optional<uint64_t>{1245620});

    TEST("Heroic, Playnite, and Lutris JSON parsers");
    const auto heroic = parseHeroicInstalledJson(
        R"({"installed":[{"app_name":"Sugar","title":"Rocket League","install_path":"/games/rl","executable":"rl.exe"}]})");
    EXPECT_EQ(heroic.size(), size_t{1});
    if (heroic.size() == 1) {
        EXPECT_EQ(heroic[0].source, std::string("heroic"));
        EXPECT_EQ(heroic[0].name, std::string("Rocket League"));
    }
    const auto playnite = parsePlayniteGameJson(
        R"({"Id":"abc-123","Name":"Cyberpunk 2077","IsInstalled":true,"InstallDirectory":"C:\\Games\\CP2077"})");
    EXPECT(playnite.has_value());
    if (playnite) {
        EXPECT_EQ(playnite->id, std::string("playnite:abc-123"));
        EXPECT_EQ(playnite->name, std::string("Cyberpunk 2077"));
    }
    const auto lutris = parseLutrisGamesJson(
        R"([{"slug":"celeste","name":"Celeste","directory":"/games/celeste","installed":true}])");
    EXPECT_EQ(lutris.size(), size_t{1});
    if (lutris.size() == 1) EXPECT_EQ(lutris[0].id, std::string("lutris:celeste"));
}

void testDenylistAndSteamCoreGuard() {
    TEST("OS-shell denylist covers gamescope, pipewire, and Steam core protection");
    EXPECT(isAppIdDenylisted("desktop"));
    EXPECT(isProcessNameDenylisted("gamescope"));
    EXPECT(isProcessNameDenylisted("gamescope-session"));
    EXPECT(isProcessNameDenylisted("gamescope-sessi")); // 15-char /proc/<pid>/comm truncation
    EXPECT(isProcessNameDenylisted("pipewire"));
    EXPECT(isProcessNameDenylisted("explorer.exe"));
    EXPECT(isProcessNameDenylisted("kwin_wayland"));

    EXPECT(isSteamCoreProcess("steam"));
    EXPECT(isSteamCoreProcess("steam.exe"));
    EXPECT(isSteamCoreProcess("/usr/lib/steam/steamwebhelper"));
    EXPECT(isSteamCoreProcess("steam_osx"));
    EXPECT(isSteamCoreProcess("steamservice.exe"));
    EXPECT(!isSteamCoreProcess("eldenring.exe"));

    EXPECT(!isGameProcessKillSafe(1, 5000, "eldenring.exe"));
    EXPECT(!isGameProcessKillSafe(5000, 5000, "eldenring.exe"));
    EXPECT(!isGameProcessKillSafe(2000, 5000, "gamescope"));
    EXPECT(!isGameProcessKillSafe(2001, 5000, "steamwebhelper"));
    EXPECT(isGameProcessKillSafe(2002, 5000, "eldenring.exe"));
}

void testHidKeyMaps() {
    TEST("USB HID 0x07 -> Windows scancode, Linux evdev, macOS CGKeyCode");
    EXPECT_EQ(hidUsageToWinScanCode(0x04).scan, uint16_t{0x1E}); // A
    EXPECT(!hidUsageToWinScanCode(0x04).extended);
    EXPECT_EQ(hidUsageToWinScanCode(0x4F).scan, uint16_t{0x4D}); // Right arrow
    EXPECT(hidUsageToWinScanCode(0x4F).extended);
    EXPECT_EQ(hidUsageToLinuxKeyCode(0x04), uint16_t{30}); // KEY_A
    EXPECT_EQ(hidUsageToLinuxKeyCode(0x28), uint16_t{28}); // KEY_ENTER
    EXPECT_EQ(hidUsageToLinuxKeyCode(0x29), uint16_t{1});  // KEY_ESC
    EXPECT_EQ(hidUsageToMacKeyCode(0x04), int16_t{0x00});  // A
    EXPECT_EQ(hidUsageToMacKeyCode(0x28), int16_t{0x24});  // Return
    EXPECT_EQ(hidUsageToMacKeyCode(0x29), int16_t{0x35});  // Escape
    EXPECT_EQ(hidUsageToMacKeyCode(0xFFFF), int16_t{-1});  // unmapped
}

void testBitrateReconfigHysteresis() {
    TEST("BitrateReconfigGate: requires >= 5% delta AND >= 250 ms elapsed");
    BitrateReconfigGate gate;
    EXPECT(gate.shouldReconfigure(0, 20'000'000, 1'000'000));
    gate.record(1'000'000);
    // 2% change after 1 s: suppressed
    EXPECT(!gate.shouldReconfigure(20'000'000, 20'400'000, 2'000'000));
    // 10% change after 100 ms: suppressed
    EXPECT(!gate.shouldReconfigure(20'000'000, 22'000'000, 1'100'000));
    // 5% change after 250 ms: accepted
    EXPECT(gate.shouldReconfigure(20'000'000, 21'000'000, 1'250'000));
    gate.record(1'250'000);
    EXPECT(!gate.shouldReconfigure(21'000'000, 25'000'000, 1'400'000));
    EXPECT(gate.shouldReconfigure(21'000'000, 25'000'000, 1'500'000));
}

void testMediaWireAndOpusSurround() {
    TEST("CURSOR_FLAG_STANDARD_SHAPE: 13-byte fast path round-trips cleanly");
    CursorHeader ch{};
    ch.flags = CURSOR_FLAG_VISIBLE | CURSOR_FLAG_STANDARD_SHAPE;
    ch.standardShapeId = 2; // ibeam
    ch.shapeGen = 77;
    ch.x = 640;
    ch.y = 360;
    std::array<uint8_t, 32> buf{};
    const size_t n = encodeCursor(ch, {}, buf);
    EXPECT_EQ(n, CURSOR_HEADER_BYTES + 1);
    const auto decoded = decodeCursor(std::span<const uint8_t>(buf.data(), n));
    EXPECT(decoded.has_value());
    if (decoded) {
        EXPECT_EQ(decoded->header.flags, ch.flags);
        EXPECT_EQ(decoded->header.standardShapeId, uint8_t{2});
        EXPECT_EQ(decoded->header.shapeGen, uint16_t{77});
        EXPECT_EQ(decoded->header.x, int16_t{640});
        EXPECT_EQ(decoded->header.y, int16_t{360});
        EXPECT(decoded->shapeChunk.empty());
    }

    TEST("Protocol 7 video/audio flags & codec negotiation (AV1, PyroWave, 4:4:4, 5.1/7.1)");
    EXPECT_EQ(VIDEO_FLAG_CHROMA_444, uint8_t{0x08});
    EXPECT_EQ(VIDEO_FLAG_FEC_GF16, uint8_t{0x10});
    EXPECT_EQ(VIDEO_FLAG_INTRA_ONLY, uint8_t{0x20});
    EXPECT_EQ(AUDIO_FLAG_PCM16, uint8_t{0x02});
    EXPECT_EQ(AUDIO_MAX_CHANNELS, uint8_t{8});

    HostScreen host{};
    host.width = 2560;
    host.height = 1440;
    host.refreshHz = 120;
    host.encoderCount = 2;
    host.encoders[0] = {VideoCodec::Av1, 3840, 2160, true, true};
    host.encoders[1] = {VideoCodec::Hevc, 3840, 2160, true, false};

    ViewerDescriptor viewer{};
    viewer.displayWidth = 2560;
    viewer.displayHeight = 1440;
    viewer.displayRefreshHz = 120;
    viewer.displayHdr10 = true;
    viewer.maxAudioChannels = 8;
    viewer.videoCount = 1;
    viewer.video[0] = {VideoCodec::Av1, 3840, 2160, 120, true, true, true};

    const auto picked = pickVideo(viewer, host);
    EXPECT(picked.has_value());
    if (picked) {
        EXPECT(picked->codec == VideoCodec::Av1);
        EXPECT(picked->chroma == ChromaSubsampling::Yuv444);
        EXPECT(picked->fecGf16);
    }
    EXPECT_EQ(pickAudioChannels(viewer), uint8_t{8});
    viewer.maxAudioChannels = 6;
    EXPECT_EQ(pickAudioChannels(viewer), uint8_t{6});
    viewer.maxAudioChannels = 2;
    EXPECT_EQ(pickAudioChannels(viewer), uint8_t{2});

    TEST("PcSoundEncoder: 2.0, 5.1 (RFC 7845 Family 1), and 7.1 (Family 1) encode 5 ms frames");
    for (int chCount : {2, 6, 8}) {
        auto enc = PcSoundEncoder::create(chCount, 5);
        EXPECT(enc.has_value());
        if (!enc) continue;
        EXPECT_EQ(enc->channels(), chCount);
        EXPECT_EQ(enc->isMultistream(), chCount > 2);
        std::vector<float> pcm(240 * static_cast<size_t>(chCount), 0.05f);
        std::array<uint8_t, 512> packet{};
        const size_t bytes = enc->encodeMultiChannel(pcm, 240, packet);
        EXPECT(bytes > 0);
    }
}

void testScreenDomainGraceAndOnGameExit() {
    TEST("ScreenDomain: 5 s launcher-handoff grace prevents premature exit, onGameExit=desktop "
         "falls back cleanly");
    HostScreen host{};
    host.width = 1920;
    host.height = 1080;
    host.refreshHz = 60;
    host.encoderCount = 1;
    host.encoders[0] = {VideoCodec::H264, 1920, 1080, false, false};

    ViewerDescriptor viewer{};
    viewer.port = 50000;
    viewer.displayWidth = 1920;
    viewer.displayHeight = 1080;
    viewer.displayRefreshHz = 60;
    viewer.maxAudioChannels = 2;
    viewer.videoCount = 1;
    viewer.video[0] = {VideoCodec::H264, 1920, 1080, 60};

    ScreenEpoch epoch{1};
    ScreenDomain domain(epoch);
    domain.setOnGameExit(OnGameExit::Desktop);
    domain.setExitGraceUs(LAUNCHER_HANDOFF_GRACE_US);
    (void)domain.onHostScreenChanged(host, host, 10);
    (void)domain.onHostSoundAvailabilityChanged(true);
    constexpr AppRef GAME = 1;
    AppPresences present{};
    present[DESKTOP_APP] = {true, true};
    present[GAME] = {true, true};
    (void)domain.onAppsUpdated(present, 1);

    ScreenPut put{};
    put.app = GAME;
    put.video = PictureTarget::Self;
    put.audio = SoundTarget::Picture;
    put.viewer = viewer;
    const auto out =
        domain.cmdLegacyPut(1, "dev-1", "Device 1", DeviceRole::Admin, put, 100, 1'000'000ULL);
    EXPECT(out.result == PutResult::Ok);
    EXPECT_EQ(projectLegacyScreenView(domain, 1).app.value_or(DESKTOP_APP), GAME);

    // Game briefly disappears during launcher handoff: first tick arms the 5 s grace timer.
    present[GAME] = {true, false};
    (void)domain.onAppsUpdated(present, 2);
    (void)domain.onTick(10'000'000ULL);
    EXPECT_EQ(projectLegacyScreenView(domain, 1).app.value_or(DESKTOP_APP), GAME);

    // Within 5 s grace (t = 13 s): still holding GAME, no end stream.
    (void)domain.onTick(13'000'000ULL);
    EXPECT_EQ(projectLegacyScreenView(domain, 1).app.value_or(DESKTOP_APP), GAME);

    // Past 5 s grace (t = 15.1 s) with onGameExit=Desktop: transitions to DESKTOP without ending!
    (void)domain.onTick(15'100'000ULL);
    const ScreenView after = projectLegacyScreenView(domain, 1);
    EXPECT_EQ(after.app.value_or(99), DESKTOP_APP);
    EXPECT(after.video == Where::Self);
}

void testSteamOsGamescopePolicy() {
    TEST("selectLinuxVirtualDisplay: active Gamescope session attaches directly to live PipeWire "
         "node instead of spawning nested gamescope --headless");
    LinuxCompositorProbe probe{};
    probe.xdgCurrentDesktop = "gamescope";
    probe.xdgSessionType = "wayland";
    probe.waylandDisplay = "gamescope-0";
    probe.gamescopeAvailable = true;
    probe.gamescopeHdrSupported = true;
    probe.gamescopePipeWireNodeAvailable = true;

    const LinuxVirtualDisplayDecision d = selectLinuxVirtualDisplay(probe, 1);
    EXPECT(d.compositor == LinuxCompositor::Gamescope);
    EXPECT(d.available);
    EXPECT(d.captureExistingGamescope);
    EXPECT(d.hdr10Supported);
}

} // namespace

int main() {
    return satellite::test::runMain("test_protocol7_steamos", [] {
        testSteamVdfAndLauncherParsers();
        testDenylistAndSteamCoreGuard();
        testHidKeyMaps();
        testBitrateReconfigHysteresis();
        testMediaWireAndOpusSurround();
        testScreenDomainGraceAndOnGameExit();
        testSteamOsGamescopePolicy();
    });
}
