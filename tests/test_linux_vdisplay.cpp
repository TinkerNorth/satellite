// SPDX-License-Identifier: LGPL-3.0-or-later
// Linux D-95 virtual display protocol framing, topology journal recovery,
// Layer-1 blanking gate, DMA-BUF fence safety, gamescope argv builder,
// Wayland ext-image-copy-capture-v1 probe, and PipeWire 5 ms null-sink tests.
#include "platform/linux/screen/dmabuf_fence.h"
#include "platform/linux/screen/linux_display_topology.h"
#include "platform/linux/screen/linux_gamescope_host.h"
#include "platform/linux/screen/linux_vdisplay.h"
#include "platform/linux/screen/linux_virtual_audio.h"
#include "platform/linux/screen/wayland_image_copy_capture.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <unistd.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::linuxos;

namespace {

std::string tempTestDir(const char* tag) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("satellite_" + std::string(tag) + "_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.string();
}

void testHyprlandAndSwayFraming() {
    TEST("Hyprland virtual output create/remove commands include HDR10 flags when enabled");
    const std::vector<std::string> sdr =
        buildHyprlandCreateCommands("SAT-VD-1", 2560U, 1440U, 240U, false);
    EXPECT_EQ(sdr.size(), size_t{2});
    EXPECT_EQ(sdr[0], std::string("output create headless SAT-VD-1"));
    EXPECT_EQ(sdr[1], std::string("keyword monitor SAT-VD-1,2560x1440@240,auto,1"));

    const std::vector<std::string> hdr =
        buildHyprlandCreateCommands("SAT-VD-2", 3840U, 2160U, 120U, true);
    EXPECT_EQ(hdr.size(), size_t{2});
    EXPECT_EQ(hdr[1],
              std::string("keyword monitor SAT-VD-2,3840x2160@120,auto,1,bitdepth,10,cm,hdr"));
    EXPECT_EQ(buildHyprlandRemoveCommand("SAT-VD-2"), std::string("output remove SAT-VD-2"));

    TEST("Sway IPC binary framing encodes/decodes magic, length, type, and HEADLESS diff");
    const std::vector<uint8_t> msg = encodeSwayIpcMessage(SWAY_IPC_RUN_COMMAND, "create_output");
    EXPECT_EQ(msg.size(), size_t{14 + 13});
    uint32_t outLen = 0U;
    uint32_t outType = 0U;
    EXPECT(decodeSwayIpcHeader(msg, outLen, outType));
    EXPECT_EQ(outLen, 13U);
    EXPECT_EQ(outType, SWAY_IPC_RUN_COMMAND);

    const std::string before = R"([{"name":"DP-1","active":true},{"name":"HEADLESS-1"}])";
    const std::string after =
        R"([{"name":"DP-1","active":true},{"name":"HEADLESS-1"},{"name":"HEADLESS-2"}])";
    const std::optional<std::string> created = parseSwayCreatedHeadlessOutput(before, after);
    EXPECT(created.has_value());
    if (created) EXPECT_EQ(*created, std::string("HEADLESS-2"));
}

void testMonitorJsonParsersAndPrivacySafeDescriptors() {
    TEST("Hyprland j/monitors and Sway GET_OUTPUTS parse into privacy-safe DisplayDescriptors");
    const std::string hyprJson = R"([
        {"name":"DP-1","width":2560,"height":1440,"refreshRate":143.99,"x":0,"y":0,"scale":1.0,"focused":true,"disabled":false},
        {"name":"SAT-VD-1","width":1920,"height":1080,"refreshRate":240.0,"x":2560,"y":0,"scale":1.0,"focused":false,"disabled":false}
    ])";
    const std::vector<JournalDisplayOutput> hOuts = parseHyprlandMonitorsJson(hyprJson);
    EXPECT_EQ(hOuts.size(), size_t{2});
    EXPECT_EQ(hOuts[0].name, std::string("DP-1"));
    EXPECT_EQ(hOuts[0].refreshHz, 144U);
    EXPECT(!hOuts[0].isVirtual);
    EXPECT(hOuts[1].isVirtual);

    const std::vector<DisplayDescriptor> hDescs = descriptorsFromLinuxOutputs(hOuts, "SAT-VD-1");
    EXPECT_EQ(hDescs.size(), size_t{2});
    EXPECT(hDescs[0].id.starts_with("disp:"));
    EXPECT_EQ(hDescs[0].label, std::string("Display 1"));
    EXPECT_EQ(hDescs[0].friendlyName, std::string("DP-1"));
    EXPECT(hDescs[0].primary);
    EXPECT(!hDescs[0].isVirtual);
    EXPECT_EQ(hDescs[1].label, std::string("Display 2"));
    EXPECT(hDescs[1].isVirtual);

    const std::string swayJson = R"([
        {"name":"HDMI-A-1","active":true,"focused":true,"scale":1.25,"current_mode":{"width":3840,"height":2160,"refresh":60000},"rect":{"x":0,"y":0,"width":3840,"height":2160}}
    ])";
    const std::vector<JournalDisplayOutput> sOuts = parseSwayOutputsJson(swayJson);
    EXPECT_EQ(sOuts.size(), size_t{1});
    EXPECT_EQ(sOuts[0].width, 3840U);
    EXPECT_EQ(sOuts[0].height, 2160U);
    EXPECT_EQ(sOuts[0].refreshHz, 60U);
    EXPECT_EQ(sOuts[0].scaleMilli, 1250U);
}

void testGamescopeArgvAndProbe() {
    TEST("Gamescope argv builder constructs headless mode flags and probes safely");
    GamescopeLaunchSpec spec;
    spec.width = 2560U;
    spec.height = 1440U;
    spec.refreshHz = 120U;
    spec.hdr10 = true;
    spec.adaptiveSync = true;
    spec.appCommand = {"steam", "-tenfoot"};
    const std::vector<std::string> argv = buildGamescopeArgv(spec);
    EXPECT(argv.size() >= 13U);
    EXPECT_EQ(argv[0], std::string("gamescope"));
    EXPECT_EQ(argv[1], std::string("--headless"));
    EXPECT_EQ(argv[3], std::string("2560"));
    EXPECT_EQ(argv[5], std::string("1440"));
    EXPECT_EQ(argv[7], std::string("120"));
    EXPECT_EQ(argv[8], std::string("--hdr-enabled"));
    EXPECT_EQ(argv[9], std::string("--adaptive-sync"));
    EXPECT_EQ(argv[10], std::string("--"));
    EXPECT_EQ(argv[11], std::string("steam"));

    const GamescopeProbeInfo probed = probeGamescope();
    EXPECT(!probed.available || !probed.executablePath.empty());
}

void testTopologyJournalLayer1GateAndRecovery() {
    TEST("LinuxDisplayTopologyPort enforces Layer-1 >= 1 frame gate and replays dirty journal");
    const std::string dir = tempTestDir("linux_topo");
    const std::string journalPath = dir + "/display_topology_journal.json";

    auto vd = std::make_shared<LinuxVirtualDisplayPort>();
    LinuxDisplayTopologyPort topo(vd, journalPath);

    // Layer-1 invariant: must refuse to blank when 0 virtual frames delivered.
    std::string err;
    EXPECT(!topo.blankPhysicalMonitors("disp:11223344", err));
    EXPECT(!err.empty());
    EXPECT(!topo.physicalMonitorsBlanked());

    // Simulate a dirty crash journal from a dead PID and verify startup recovery clears dirty.
    DisplayTopologyJournal dirty;
    dirty.dirty = true;
    dirty.ownerPid = 999999999ULL;
    dirty.bootId = "previous-boot-id";
    dirty.platform = "linux";
    JournalDisplayOutput out;
    out.id = formatLinuxDisplayId("DP-1");
    out.name = "DP-1";
    out.enabled = true;
    out.primary = true;
    out.width = 1920U;
    out.height = 1080U;
    out.refreshHz = 60U;
    dirty.outputs.push_back(out);

    satellite::JournalFile<DisplayTopologyJournal> journal(
        journalPath, &serializeDisplayTopologyJournal, &parseDisplayTopologyJournal);
    EXPECT(journal.change([&](DisplayTopologyJournal& kept) { kept = dirty; }));
    {
        const satellite::test::Unreadable held(journalPath);
        EXPECT(!topo.recoverFromDirtyJournalOnStartup(err));
        EXPECT_EQ(err, std::string("The journal of the displays cannot be read"));
    }
    EXPECT(journal.read().journal == dirty);
    static_cast<void>(topo.recoverFromDirtyJournalOnStartup(err));
    const std::optional<DisplayTopologyJournal> after = journal.read().journal;
    EXPECT(after && !after->dirty);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testPipeWireNullSinkPropertiesAndAudioJournal() {
    TEST("PipeWire 5 ms null sink properties enforce quantum=240 and object.linger=false");
    const auto props = buildPipeWireNullSinkProperties();
    const auto findProp = [&](std::string_view key) -> std::string {
        for (const auto& kv : props) {
            if (kv.first == key) return kv.second;
        }
        return {};
    };
    EXPECT_EQ(findProp("factory.name"), std::string("support.null-audio-sink"));
    EXPECT_EQ(findProp("media.class"), std::string("Audio/Sink"));
    EXPECT_EQ(findProp("audio.channels"), std::string("2"));
    EXPECT_EQ(findProp("audio.rate"), std::string("48000"));
    EXPECT_EQ(findProp("node.force-quantum"), std::string("240"));
    EXPECT_EQ(findProp("object.linger"), std::string("false"));

    const std::string dir = tempTestDir("linux_audio");
    const std::string journalPath = dir + "/audio_state_journal.json";
    AudioStateJournal dirty;
    dirty.dirty = true;
    dirty.ownerPid = 999999999ULL;
    dirty.bootId = "previous-boot-id";
    dirty.platform = "linux";
    dirty.previousDefaultDeviceName = "alsa_output.pci-0000_00_1f.3.analog-stereo";
    dirty.virtualSinkName = LINUX_VIRTUAL_SINK_NAME;
    satellite::JournalFile<AudioStateJournal> journal(journalPath, &serializeAudioStateJournal,
                                                      &parseAudioStateJournal);
    EXPECT(journal.change([&](AudioStateJournal& kept) { kept = dirty; }));

    LinuxVirtualAudioSink sink(journalPath);
    std::string err;
    {
        const satellite::test::Unreadable held(journalPath);
        EXPECT(!sink.recoverFromDirtyJournalOnStartup(err));
        EXPECT(!sink.activate(err));
        EXPECT_EQ(err, std::string("The journal of the sound cannot be read"));
        EXPECT(!sink.active());
    }
    EXPECT(journal.read().journal == dirty);
    static_cast<void>(sink.recoverFromDirtyJournalOnStartup(err));
    const std::optional<AudioStateJournal> after = journal.read().journal;
    EXPECT(after && !after->dirty);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testDmaBufFenceAndWaylandHeadlessSafety() {
    TEST("DMA-BUF fence helpers and Wayland ext-image-copy-capture-v1 handle invalid/headless "
         "safely");
    const DmaBufFenceWaitResult badSync = waitSyncFileFd(-1, 5);
    EXPECT(!badSync.ok);
    const DmaBufFenceWaitResult badObj = waitExplicitSyncObj(-1, 0U, 0ULL, 5);
    EXPECT(!badObj.ok);
    const DmaBufFenceWaitResult badImp = waitImplicitDmaBufReadFence(-1, 5);
    EXPECT(!badImp.ok);
    const ScopedDmaBufCpuRead badCpu(-1);
    EXPECT(!badCpu.ok());

    const WaylandImageCopyProbe wlProbe = probeWaylandExtImageCopyCapture();
    EXPECT(!wlProbe.supported || wlProbe.waylandReachable);
    WaylandImageCopyCapture cap;
    cap.stop();
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_vdisplay", [] {
        satellite::test::beNobodySpecial();
        testHyprlandAndSwayFraming();
        testMonitorJsonParsersAndPrivacySafeDescriptors();
        testGamescopeArgvAndProbe();
        testTopologyJournalLayer1GateAndRecovery();
        testPipeWireNullSinkPropertiesAndAudioJournal();
        testDmaBufFenceAndWaylandHeadlessSafety();
    });
}
