// SPDX-License-Identifier: LGPL-3.0-or-later

// Cross-platform unit tests for Wave A2's pure Windows virtual-display &
// virtual-audio modules: broker protocol codecs, restricted-SID SDDL & peer
// image trust checks, Layer-2 heartbeat watchdog, multi-monitor opaque ID &
// privacy label helpers, third-party VDD priority selection, virtual audio
// endpoint classification, 100 ms verified-loopback mute guard, and atomic
// audio state journal round-trip. Runs on macOS, Linux, and Windows.
#include "broker_protocol.h"
#include "platform/windows/screen/third_party_vdd.h"
#include "platform/windows/screen/win_display_enum.h"
#include "platform/windows/screen/win_virtual_audio.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::win;
using namespace satellite::vdisplay;

namespace {

void testBrokerProtocolRoundTrip() {
    TEST("broker request and response JSON-line round-trip preserves all fields");
    BrokerRequest req;
    req.requestId = 42ULL;
    req.op = BrokerOp::CreateSession;
    req.width = 2560U;
    req.height = 1440U;
    req.refreshHz = 240U;
    req.renderAdapterLuidLow = 0x12345678U;
    req.renderAdapterLuidHigh = 1;
    req.clientIdentitySlot = 7U;
    req.clientSerial = 0x53415407U;
    req.hdr10 = true;
    req.inDriverEncode = true;
    req.cursorSeparate = true;
    req.realtimeGpuPrio = true;
    req.virtualDisplayId = "disp:deadbeef";
    req.virtualFramesDelivered = 12ULL;
    req.heartbeatUs = 987654321ULL;

    const std::string wireReq = serializeBrokerRequest(req);
    const auto parsedReq = parseBrokerRequest(wireReq);
    EXPECT(parsedReq.has_value());
    if (parsedReq) {
        EXPECT_EQ(parsedReq->requestId, 42ULL);
        EXPECT_EQ(parsedReq->op, BrokerOp::CreateSession);
        EXPECT_EQ(parsedReq->width, 2560U);
        EXPECT_EQ(parsedReq->height, 1440U);
        EXPECT_EQ(parsedReq->refreshHz, 240U);
        EXPECT_EQ(parsedReq->renderAdapterLuidLow, 0x12345678U);
        EXPECT_EQ(parsedReq->renderAdapterLuidHigh, 1);
        EXPECT_EQ(parsedReq->clientIdentitySlot, uint8_t{7U});
        EXPECT_EQ(parsedReq->clientSerial, 0x53415407U);
        EXPECT(parsedReq->hdr10);
        EXPECT(parsedReq->inDriverEncode);
        EXPECT(parsedReq->cursorSeparate);
        EXPECT_EQ(parsedReq->virtualDisplayId, "disp:deadbeef");
        EXPECT_EQ(parsedReq->virtualFramesDelivered, 12ULL);
    }

    BrokerResponse resp;
    resp.requestId = 42ULL;
    resp.ok = true;
    resp.driverInstalled = true;
    resp.driverHealthy = true;
    resp.driverVersion = "2.5.0.0";
    resp.capabilitiesMask = 0x1FU;
    resp.maxRefreshHz = 1000U;
    resp.inDriverEncode = true;
    resp.hdr10Supported = true;
    resp.displayId = "disp:01234567";
    resp.activeWidth = 2560U;
    resp.activeHeight = 1440U;
    resp.activeRefreshHz = 240U;
    resp.controlSectionHandle = 0x100ULL;
    resp.auRingSectionHandle = 0x200ULL;
    resp.cursorSectionHandle = 0x300ULL;
    resp.orderEventHandle = 0x400ULL;
    resp.auReadyEventHandle = 0x500ULL;
    resp.cursorEventHandle = 0x600ULL;
    resp.auRingBytes = 8U * 1024U * 1024U;

    const std::string wireResp = serializeBrokerResponse(resp);
    const auto parsedResp = parseBrokerResponse(wireResp);
    EXPECT(parsedResp.has_value());
    if (parsedResp) {
        EXPECT(parsedResp->ok);
        EXPECT_EQ(parsedResp->requestId, 42ULL);
        EXPECT_EQ(parsedResp->driverVersion, "2.5.0.0");
        EXPECT_EQ(parsedResp->maxRefreshHz, 1000U);
        EXPECT(parsedResp->inDriverEncode);
        EXPECT(parsedResp->hdr10Supported);
        EXPECT_EQ(parsedResp->displayId, "disp:01234567");
        EXPECT_EQ(parsedResp->controlSectionHandle, 0x100ULL);
        EXPECT_EQ(parsedResp->auRingSectionHandle, 0x200ULL);
        EXPECT_EQ(parsedResp->auRingBytes, 8U * 1024U * 1024U);
    }

    EXPECT(!parseBrokerRequest("not-json").has_value());
    EXPECT(!parseBrokerResponse("{broken").has_value());
}

void testBrokerSecurityAndWatchdog() {
    TEST("SID validation rejects SDDL injection and accepts real Windows SIDs");
    EXPECT(isValidWindowsSidString("S-1-5-21-3623811015-3361044348-30300820-1013"));
    EXPECT(isValidWindowsSidString("S-1-5-18"));
    EXPECT(!isValidWindowsSidString(""));
    EXPECT(!isValidWindowsSidString("S-1-5-21)(A;;GA;;;WD)"));
    EXPECT(!isValidWindowsSidString("WD"));

    const std::string sddl = buildRestrictedSidSddl("S-1-5-21-3623811015-3361044348-30300820-1013");
    EXPECT(sddl.find("S-1-5-21-3623811015-3361044348-30300820-1013") != std::string::npos);
    EXPECT(sddl.find(";;;WD)") == std::string::npos); // Never grants Everyone!

    const std::string badSddl = buildRestrictedSidSddl("S-1-5-21)(A;;GA;;;WD)");
    EXPECT_EQ(badSddl, "D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    EXPECT(badSddl.find(";;;WD)") == std::string::npos);

    const std::string pipeSddl = buildBrokerPipeSddl();
    EXPECT(pipeSddl.find(";;;SY)") != std::string::npos);
    EXPECT(pipeSddl.find(";;;IU)") != std::string::npos);
    EXPECT(pipeSddl.find(";;;WD)") == std::string::npos);

    TEST("peer image path check requires sibling satellite.exe in exact install directory");
    const std::string brokerPath = R"(C:\Program Files\Satellite\satellite-vdisplay-broker.exe)";
    EXPECT(isTrustedSatelliteImagePath(R"(C:\Program Files\Satellite\satellite.exe)", brokerPath));
    EXPECT(
        isTrustedSatelliteImagePath(R"(\\?\C:\Program Files\Satellite\SATELLITE.EXE)", brokerPath));
    EXPECT(!isTrustedSatelliteImagePath(R"(C:\Users\Evil\Downloads\satellite.exe)", brokerPath));
    EXPECT(!isTrustedSatelliteImagePath(R"(C:\Program Files\Satellite\other.exe)", brokerPath));
    EXPECT(!isTrustedSatelliteImagePath(R"(C:\Program Files\Satellite\..\Temp\satellite.exe)",
                                        brokerPath));

    TEST("Layer-2 watchdog triggers on client exit or heartbeat timeout > 5000 ms");
    EXPECT(!brokerWatchdogExpired(false, true, 0ULL, 100'000ULL));
    EXPECT(brokerWatchdogExpired(true, true, 10'000ULL, 10'001ULL));
    EXPECT(!brokerWatchdogExpired(true, false, 10'000ULL, 14'999ULL));
    EXPECT(brokerWatchdogExpired(true, false, 10'000ULL, 15'001ULL));
}

void testDisplayEnumAndThirdPartyVddHelpers() {
    TEST("opaque display IDs are deterministic and privacy labels omit hardware names");
    const std::string id1 = computeStableDisplayId(0x1111U, 0, 1U, R"(\\.\DISPLAY1)");
    const std::string id1Repeat = computeStableDisplayId(0x1111U, 0, 1U, R"(\\.\DISPLAY1)");
    const std::string id2 = computeStableDisplayId(0x1111U, 0, 2U, R"(\\.\DISPLAY2)");
    EXPECT_EQ(id1, id1Repeat);
    EXPECT(id1 != id2);
    EXPECT(id1.rfind("disp:", 0) == 0U);
    EXPECT_EQ(formatPrivacySafeDisplayLabel(1U), "Display 1");
    EXPECT_EQ(formatPrivacySafeDisplayLabel(2U), "Display 2");

    TEST("virtual display and 3rd-party VDD classifiers identify known signed drivers");
    EXPECT_EQ(classifyVirtualDisplayText("TinkerNorth SatelliteVDisplay"),
              VirtualDisplayDriverId::Satellite);
    EXPECT_EQ(classifyVirtualDisplayText("SudoMaker Virtual Display Adapter (SudoVDA)"),
              VirtualDisplayDriverId::SudoVda);
    EXPECT_EQ(classifyVirtualDisplayText("Virtual Display Driver (MttVDD)"),
              VirtualDisplayDriverId::MttVdd);
    EXPECT_EQ(classifyVirtualDisplayText("Parsec Virtual Display Adapter"),
              VirtualDisplayDriverId::MttVdd);
    EXPECT_EQ(classifyVirtualDisplayText("DELL U2723QE"), VirtualDisplayDriverId::None);

    EXPECT_EQ(classifyThirdPartyVdd("SudoVDA"), VirtualDisplayDriverId::SudoVda);
    EXPECT_EQ(classifyThirdPartyVdd("ROOT\\MTTVDD\\0000"), VirtualDisplayDriverId::MttVdd);
    EXPECT_EQ(classifyThirdPartyVdd("SatelliteVDisplay"), VirtualDisplayDriverId::None);

    const std::vector<ThirdPartyVddCandidate> cands = {
        {VirtualDisplayDriverId::MttVdd, "MttVDD", "dev1", "disp:1", false, false, 120U},
        {VirtualDisplayDriverId::SudoVda, "SudoVDA", "dev2", "disp:2", true, true, 240U},
        {VirtualDisplayDriverId::MttVdd, "Parsec VDD", "dev3", "disp:3", true, false, 120U},
    };
    const ThirdPartyVddCandidate best = pickBestThirdPartyVdd(cands);
    EXPECT_EQ(best.id, VirtualDisplayDriverId::SudoVda);
    EXPECT_EQ(best.displayId, "disp:2");
}

void testVirtualAudioAndMuteGuard() {
    TEST("virtual render endpoint classifier recognizes dedicated sinks and excludes gamepads");
    EXPECT(isKnownVirtualRenderEndpoint("Satellite Virtual Audio", "SatelliteVAudio", {}));
    EXPECT(isKnownVirtualRenderEndpoint("CABLE Input (VB-Audio Virtual Cable)", "VB-Audio", {}));
    EXPECT(isKnownVirtualRenderEndpoint("Steam Streaming Speakers", "", {}));
    EXPECT(isKnownVirtualRenderEndpoint("VoiceMeeter Input (VB-Audio VoiceMeeter VAIO)", "", {}));
    EXPECT(!isKnownVirtualRenderEndpoint("Speakers (Realtek(R) Audio)", "High Definition Audio",
                                         {"HDAUDIO\\FUNC_01"}));
    EXPECT(!isKnownVirtualRenderEndpoint("Headset Earphone (DualSense Wireless Controller)",
                                         "Wireless Controller", {}));

    TEST("100 ms verified-loopback mute guard passes when loopback survives mute");
    LoopbackContinuityProbe probe;
    probe.beginObserving();
    std::array<float, 480> silentBlock{};
    std::array<float, 480> toneBlock{};
    toneBlock.fill(0.25f);

    // Pre-mute silence must NOT arm mute verification prematurely.
    EXPECT(!probe.onPreMuteBlock(silentBlock, false));
    EXPECT(!probe.readyToArmMute());

    // Real audio arrives -> ready to arm mute.
    EXPECT(probe.onPreMuteBlock(toneBlock, false));
    EXPECT(probe.readyToArmMute());
    probe.armMuteVerification(1'000'000ULL);
    EXPECT_EQ(probe.state(), MuteGuardState::WaitingPostMute);

    // Non-silent block arrives after mute -> driver preserves loopback!
    EXPECT_EQ(probe.onPostMuteBlock(toneBlock, false, 1'010'000ULL),
              MuteGuardState::VerifiedSilentSpeakersOk);

    TEST("100 ms verified-loopback mute guard flags MuteBreaksLoopback when mute zeroes audio");
    probe.reset();
    probe.beginObserving();
    EXPECT(probe.onPreMuteBlock(toneBlock, false));
    probe.armMuteVerification(2'000'000ULL);
    EXPECT_EQ(probe.onPostMuteBlock(silentBlock, false, 2'050'000ULL),
              MuteGuardState::WaitingPostMute);
    EXPECT_EQ(probe.onPostMuteBlock(silentBlock, true, 2'100'000ULL),
              MuteGuardState::MuteBreaksLoopback);

    TEST("AudioStateJournal JSON round-trip preserves crash recovery fields");
    AudioStateJournal orig;
    orig.active = true;
    orig.ownerPid = 12345ULL;
    orig.priorConsoleId = "{0.0.0.00000000}.{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}";
    orig.priorMultimediaId = orig.priorConsoleId;
    orig.priorCommunicationsId = "{0.0.0.00000000}.{11111111-2222-3333-4444-555555555555}";
    orig.mutedEndpointId = orig.priorConsoleId;
    orig.mutedBySatellite = true;

    const std::string json = serializeAudioStateJournal(orig);
    AudioStateJournal parsed;
    EXPECT(parseAudioStateJournal(json, parsed));
    EXPECT(parsed == orig);
}

} // namespace

int main() {
    return satellite::test::runMain("test_vdisplay_broker_protocol", [] {
        testBrokerProtocolRoundTrip();
        testBrokerSecurityAndWatchdog();
        testDisplayEnumAndThirdPartyVddHelpers();
        testVirtualAudioAndMuteGuard();
    });
}
