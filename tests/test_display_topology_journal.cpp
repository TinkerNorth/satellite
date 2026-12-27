// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_topology_journal.h"
#include "test_util.h"

using namespace satellite::screen;

namespace {

void testDisplayJournalRoundTripAndReplayPolicy() {
    TEST("DisplayTopologyJournal round-trips JSON cleanly and rejects garbage");
    DisplayTopologyJournal in;
    in.dirty = true;
    in.ownerPid = 4242;
    in.bootId = "boot-uuid-1";
    in.startedAtMs = 1763586251000LL;
    in.platform = "windows";
    in.rawWindowsPaths = "deadbeef";
    in.rawWindowsModes = "cafebabe";
    in.disabledDevnodeIds = {"DISPLAY\\DELA001\\5&1234"};
    JournalDisplayOutput out1;
    out1.id = "mon-1";
    out1.name = "DISPLAY1";
    out1.enabled = true;
    out1.primary = true;
    out1.isVirtual = false;
    out1.width = 2560;
    out1.height = 1440;
    out1.refreshHz = 144;
    out1.posX = 0;
    out1.posY = 0;
    out1.scaleMilli = 1250;
    out1.rotation = 0;
    out1.devnodeInstanceId = "DISPLAY\\DELA001\\5&1234";
    in.outputs.push_back(out1);

    const std::string text = serializeDisplayTopologyJournal(in);
    const auto parsed = parseDisplayTopologyJournal(text);
    EXPECT(parsed.has_value());
    if (parsed) EXPECT(*parsed == in);

    EXPECT(!parseDisplayTopologyJournal("not json").has_value());
    EXPECT(!parseDisplayTopologyJournal(R"({"version":99})").has_value());

    TEST("shouldReplayDisplayJournal replays after crash or reboot, never for live owner");
    EXPECT(!shouldReplayDisplayJournal(in, 4242, true, "boot-uuid-1"));
    EXPECT(shouldReplayDisplayJournal(in, 4242, false, "boot-uuid-1"));
    EXPECT(shouldReplayDisplayJournal(in, 9999, true, "boot-uuid-1"));
    EXPECT(shouldReplayDisplayJournal(in, 4242, true, "boot-uuid-2"));
    in.dirty = false;
    EXPECT(!shouldReplayDisplayJournal(in, 9999, false, "boot-uuid-2"));

    TEST("topologyHasActivePhysicalOutput distinguishes physical vs virtual-only outputs");
    JournalDisplayOutput virt = out1;
    virt.id = "virt-1";
    virt.isVirtual = true;
    EXPECT(!topologyHasActivePhysicalOutput({virt}));
    JournalDisplayOutput disabledPhys = out1;
    disabledPhys.enabled = false;
    EXPECT(!topologyHasActivePhysicalOutput({virt, disabledPhys}));
    EXPECT(topologyHasActivePhysicalOutput({virt, out1}));
}

void testAudioJournalRoundTripAndReplayPolicy() {
    TEST("AudioStateJournal round-trips JSON cleanly and triggers replay on dirty crash/reboot");
    AudioStateJournal in;
    in.dirty = true;
    in.ownerPid = 777;
    in.bootId = "boot-a";
    in.startedAtMs = 1763586259000LL;
    in.platform = "linux";
    in.previousDefaultDeviceId = "alsa_output.pci-0000_00_1f.3.analog-stereo";
    in.previousDefaultDeviceName = "Speakers";
    in.wasMuted = false;
    in.muteAppliedBySatellite = true;
    in.virtualSinkName = "satellite-virtual-sink";

    const auto parsed = parseAudioStateJournal(serializeAudioStateJournal(in));
    EXPECT(parsed.has_value());
    if (parsed) EXPECT(*parsed == in);

    EXPECT(!shouldReplayAudioJournal(in, 777, true, "boot-a"));
    EXPECT(shouldReplayAudioJournal(in, 888, false, "boot-a"));
    EXPECT(shouldReplayAudioJournal(in, 777, true, "boot-b"));
    in.dirty = false;
    EXPECT(!shouldReplayAudioJournal(in, 888, false, "boot-b"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_display_topology_journal", [] {
        testDisplayJournalRoundTripAndReplayPolicy();
        testAudioJournalRoundTripAndReplayPolicy();
    });
}
