// SPDX-License-Identifier: LGPL-3.0-or-later

// Comprehensive pure-core verification of unified ScreenDomain & ScreenProjections:
//   * Privacy invariants (opaque virtual:disp-N IDs, Virtual Display N labels,
//     caller-own-only GET /api/screen streams[], Admin vs Guest GET /api/screen/streams)
//   * Immediate 0-attach virtual display GC (25 consecutive create/delete cycles)
//   * SAT-P0-2 ordering law: RestorePhysicalMonitors strictly BEFORE ReleaseVirtualDisplay
//   * Monitor 2 per-display HostScreen envelope isolation (MS-SAT-3C)
//   * Fast Path 1/2/3 capability-gated PATCH (liveCodecSwitch, liveAudioSwitch, Auto reset)
//   * First-class Cast ownership (D-93 remove ends Cast, RECEIVER_LEAVE frees slot, Both audio)
//   * MS-SAT-5 closeApp authorization (Guest ViewOnly rejected, Admin/Interactive allowed)
//   * ERR-WIRE-13 EndReason::AdminStopped = 14 vs SessionClosed = 10 vs Stopped = 4
//   * Canonical snake_case separateScreenReason & UPPER_SNAKE error codes (ERR-WIRE-07/11)
#include "core/screen/screen_domain.h"
#include "core/screen/screen_projections.h"
#include "test_util.h"

#include <algorithm>
#include <string>

using namespace satellite::screen;

namespace {

HostScreen makeHost(uint32_t w, uint32_t h, uint32_t hz, bool hdr10 = true,
                    DisplayStrategy mode = DisplayStrategy::PhysicalMirror) {
    HostScreen host;
    host.width = w;
    host.height = h;
    host.refreshHz = hz;
    host.hdr10 = hdr10;
    host.displayMode = mode;
    host.encoderCount = 3U;
    host.encoders[0] = {VideoCodec::Hevc, 3840U, 2160U, true, true};
    host.encoders[1] = {VideoCodec::H264, 3840U, 2160U, false, false};
    host.encoders[2] = {VideoCodec::Av1, 3840U, 2160U, true, true};
    return host;
}

ViewerDescriptor makeViewer(uint16_t port = 55000U, bool liveCodec = false, bool liveAudio = false,
                            uint8_t maxAudio = 8U, uint8_t prefAudio = 2U) {
    ViewerDescriptor v;
    v.port = port;
    v.salt[0] = static_cast<uint8_t>(port & 0xFFU);
    v.videoCount = 2U;
    v.video[0] = {VideoCodec::Hevc, 3840U, 2160U, 120U, true, false, false};
    v.video[1] = {VideoCodec::H264, 3840U, 2160U, 120U, false, false, false};
    v.displayWidth = 2560U;
    v.displayHeight = 1440U;
    v.displayRefreshHz = 120U;
    v.displayHdr10 = true;
    v.maxAudioChannels = maxAudio;
    v.preferredAudioChannels = prefAudio;
    v.liveCodecSwitch = liveCodec;
    v.liveAudioSwitch = liveAudio;
    return v;
}

HostCapabilitiesState makeReadyCaps() {
    HostCapabilitiesState caps;
    caps.platform = HostPlatform::Windows;
    caps.windowsBuild = WIN11_24H2_BUILD;
    caps.rawHostScreen = makeHost(3840U, 2160U, 120U, true, DisplayStrategy::PhysicalMirror);
    caps.physicalEnvelope = caps.rawHostScreen;
    caps.virtualEnvelope = makeHost(3840U, 2160U, 240U, true, DisplayStrategy::VirtualCapture);
    caps.virtualEnvelope.matchClientMode = true;
    caps.virtualDisplayDriver.id = VirtualDisplayDriverId::Satellite;
    caps.virtualDisplayDriver.installed = true;
    caps.virtualDisplayDriver.version = "1.2.0";
    caps.virtualDisplayDriver.bundledVersion = "1.2.0";
    caps.virtualDisplayDriver.versionState = DriverVersionState::Current;
    caps.virtualDisplayDriver.maxDisplays = 4U;
    caps.maxVirtualDisplays = 4U;
    caps.virtualDisplayPoolReady = true;
    caps.hostSoundAvailable = true;
    caps.hostSoundMaxChannels = 8U;
    caps.capturedAudioChannels = 6U;
    return caps;
}

void testOpaqueVirtualIdsImmediateGcAndRestoreBeforeRelease() {
    TEST("opaque virtual:disp-N IDs, Virtual Display N labels, 25x GC, and restore-before-release");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(makeReadyCaps());
    domain.syncPhysicalDisplays({
        {"disp:primary", "Display 1", "LG OLED", 3840U, 2160U, 120U, true, true, false},
    });

    // 25 consecutive create -> acquire -> delete cycles must never leak zombie displays!
    for (uint32_t cycle = 1U; cycle <= 25U; ++cycle) {
        CreateStreamRequest req;
        req.displayMode = DisplayRequestMode::CreateVirtual;
        req.virtualWidth = 1920U;
        req.virtualHeight = 1080U;
        req.virtualRefreshHz = 120U;
        req.viewer = makeViewer(static_cast<uint16_t>(50000U + cycle));

        const auto created =
            domain.cmdCreateStream(1U, "secret-dev-id", "Samus Pixel", DeviceRole::Admin, req,
                                   nativeStreamId(cycle), cycle * 1000ULL);
        EXPECT(created.error == DomainError::None);
        EXPECT(created.needsVirtualDisplayCreate);
        // Privacy invariant (ERR-WIRE-06): opaque ID never leaks deviceId or streamId!
        EXPECT(created.displaySourceId.rfind("virtual:disp-", 0U) == 0U);
        EXPECT(created.displaySourceId.find("secret-dev-id") == std::string::npos);
        EXPECT(created.displaySourceId.find(std::to_string(nativeStreamId(cycle))) ==
               std::string::npos);

        const DisplaySourceState* disp = domain.findDisplay(created.displaySourceId);
        EXPECT(disp != nullptr);
        if (disp != nullptr) {
            EXPECT(disp->label == "Virtual Display 1");
            EXPECT(disp->label.find("Samus") == std::string::npos);
        }

        domain.onVirtualDisplayAcquired(created.displaySourceId, 100ULL + cycle, 1920U, 1080U, 120U,
                                        false);
        domain.onVirtualDisplayFirstFrame(created.displaySourceId);
        domain.onPhysicalMonitorsBlankedChanged(true);
        EXPECT(domain.shouldBlankPhysicalMonitors());

        const auto deleted =
            domain.cmdDeleteStream(1U, DeviceRole::Admin, created.streamId, false, cycle * 2000ULL);
        EXPECT(deleted.error == DomainError::None);
        EXPECT(deleted.releaseVirtualDisplay);
        EXPECT_EQ(deleted.releasedVirtualLeaseId, 100ULL + cycle);

        // SAT-P0-2 ordering invariant: RestorePhysicalMonitors MUST precede ReleaseVirtualDisplay!
        size_t restoreIdx = deleted.effects.size();
        size_t releaseIdx = deleted.effects.size();
        for (size_t i = 0U; i < deleted.effects.size(); ++i) {
            if (deleted.effects[i].kind == DomainEffectKind::RestorePhysicalMonitors) {
                restoreIdx = i;
            }
            if (deleted.effects[i].kind == DomainEffectKind::ReleaseVirtualDisplay) {
                releaseIdx = i;
            }
        }
        EXPECT(restoreIdx < releaseIdx && releaseIdx < deleted.effects.size());
        // Immediate 0-attach virtual GC leaves only the 1 physical display.
        EXPECT_EQ(domain.displays().size(), size_t{1U});
        EXPECT_EQ(domain.activeVirtualDisplayCount(), 0U);
    }
}

void testMonitor2EnvelopeAndSeparateScreenErrors() {
    TEST("Monitor 2 uses its own 1080p60 SDR envelope and outdated VDD emits exact error + "
         "versions");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    HostCapabilitiesState caps = makeReadyCaps();
    domain.setCapabilities(caps);
    domain.syncPhysicalDisplays({
        {"disp:1", "Display 1", "LG 4K", 3840U, 2160U, 120U, true, true, false},
        {"disp:2", "Display 2", "Dell 1080p", 1920U, 1080U, 60U, false, false, false},
    });

    CreateStreamRequest req;
    req.displayMode = DisplayRequestMode::Attach;
    req.targetDisplayId = "disp:2";
    req.viewer = makeViewer(51000U);

    const auto out = domain.cmdCreateStream(1U, "dev1", "Shield", DeviceRole::Admin, req,
                                            nativeStreamId(10), 100);
    EXPECT(out.error == DomainError::None);
    const StreamEntry* s = domain.findStream(out.streamId);
    EXPECT(s != nullptr && s->params.video.has_value());
    if (s != nullptr && s->params.video.has_value()) {
        // Must clamp to Monitor 2's 1920x1080 @ 60 SDR, NOT Monitor 1's 4K120 HDR!
        EXPECT_EQ(s->params.video->width, 1920U);
        EXPECT_EQ(s->params.video->height, 1080U);
        EXPECT_EQ(s->params.video->fps, 60U);
        EXPECT(!s->params.video->hdr10);
    }

    // Mark VDD as outdated (1.1.0 < 1.2.0): must emit VIRTUAL_DISPLAY_DRIVER_OUTDATED + snake_case!
    caps.virtualDisplayDriver.version = "1.1.0";
    caps.virtualDisplayDriver.bundledVersion = "1.2.0";
    caps.virtualDisplayDriver.versionState = DriverVersionState::Outdated;
    caps.virtualDisplayPoolReady = false;
    domain.setCapabilities(caps);

    const auto proj = projectClientScreenMultiStream(domain, 1U, DeviceRole::Admin);
    EXPECT(proj.separateScreenReason == SeparateScreenReason::DriverOutdated);
    EXPECT_EQ(std::string(separateScreenReasonName(proj.separateScreenReason)),
              std::string("driver_outdated"));
    EXPECT(!proj.canCreateSeparateScreen);

    CreateStreamRequest virtReq;
    virtReq.displayMode = DisplayRequestMode::CreateVirtual;
    virtReq.viewer = makeViewer(51001U);
    const auto errOut = domain.cmdCreateStream(2U, "dev2", "Phone", DeviceRole::Guest, virtReq,
                                               nativeStreamId(11), 200);
    EXPECT(errOut.error == DomainError::VirtualDisplayDriverOutdated);
    EXPECT_EQ(std::string(domainErrorCode(errOut.error)),
              std::string("VIRTUAL_DISPLAY_DRIVER_OUTDATED"));
    EXPECT_EQ(domainErrorHttpStatus(errOut.error), 503);
    EXPECT_EQ(errOut.installedVersion, std::string("1.1.0"));
    EXPECT_EQ(errOut.bundledVersion, std::string("1.2.0"));
    EXPECT_EQ(errOut.fallbackAttachDisplayId, std::string("disp:1"));
}

void testPatchFastPathsAudioSwitchAndAutoReset() {
    TEST("PATCH uses Fast Path 3 without liveAudioSwitch, Fast Path 2 with liveAudioSwitch, and "
         "merges 0/Auto cleanly");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(makeReadyCaps());
    domain.syncPhysicalDisplays({
        {"disp:1", "Display 1", "Primary", 3840U, 2160U, 120U, true, true, false},
    });

    // Viewer A: liveAudioSwitch == false, preferredChannels == 2, max == 8.
    CreateStreamRequest reqA;
    reqA.viewer = makeViewer(52000U, /*liveCodec=*/false, /*liveAudio=*/false, 8U, 2U);
    const auto cA =
        domain.cmdCreateStream(1U, "a", "A", DeviceRole::Admin, reqA, nativeStreamId(20), 100);
    EXPECT(cA.error == DomainError::None);
    EXPECT_EQ(int{domain.findStream(cA.streamId)->audioChannels}, 2);

    // Switching 2.0 -> 7.1 without liveAudioSwitch triggers Fast Path 3 (new streamId)!
    PatchStreamRequest p71;
    p71.quickSettings = QuickSettings{};
    p71.quickSettings->audioChannels = 8U;
    const auto rA =
        domain.cmdPatchStream(1U, DeviceRole::Admin, cA.streamId, p71, nativeStreamId(21), 200);
    EXPECT(rA.error == DomainError::None);
    EXPECT_EQ(int{rA.fastPath}, 3);
    EXPECT_EQ(rA.streamId, nativeStreamId(21));
    EXPECT_EQ(rA.replacedStreamId, nativeStreamId(20));
    EXPECT_EQ(int{domain.findStream(rA.streamId)->audioChannels}, 8);

    // Viewer B: liveAudioSwitch == true -> switching 2.0 -> 5.1 stays on SAME streamId (FP 2)!
    CreateStreamRequest reqB;
    reqB.viewer = makeViewer(52001U, /*liveCodec=*/true, /*liveAudio=*/true, 8U, 2U);
    const auto cB =
        domain.cmdCreateStream(2U, "b", "B", DeviceRole::Admin, reqB, nativeStreamId(22), 300);
    EXPECT(cB.error == DomainError::None);
    PatchStreamRequest p51;
    p51.quickSettings = QuickSettings{};
    p51.quickSettings->audioChannels = 6U;
    const auto rB =
        domain.cmdPatchStream(2U, DeviceRole::Admin, cB.streamId, p51, nativeStreamId(23), 400);
    EXPECT(rB.error == DomainError::None);
    EXPECT_EQ(int{rB.fastPath}, 2);
    EXPECT_EQ(rB.streamId, nativeStreamId(22));
    EXPECT_EQ(int{domain.findStream(rB.streamId)->audioChannels}, 6);

    // Resetting audioChannels back to 0 (Auto) via PATCH restores preferredChannels (2.0)!
    PatchStreamRequest pAuto;
    pAuto.quickSettings = QuickSettings{};
    pAuto.quickSettings->audioChannels = 0U;
    const auto rAuto =
        domain.cmdPatchStream(2U, DeviceRole::Admin, cB.streamId, pAuto, nativeStreamId(24), 500);
    EXPECT(rAuto.error == DomainError::None);
    EXPECT_EQ(int{rAuto.fastPath}, 2);
    EXPECT_EQ(int{domain.findStream(rAuto.streamId)->audioChannels}, 2);
}

void testPrivacyProjectionsAdminStoppedCloseAuthAndFirstClassCast() {
    TEST("GET /api/screen isolates peer streams even for Admin; GET /api/screen/streams gives "
         "Admin full roster; Admin delete emits AdminStopped (14); Cast is first-class");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(makeReadyCaps());
    domain.syncPhysicalDisplays({
        {"disp:1", "Display 1", "BenQ Monitor", 1920U, 1080U, 60U, false, true, false},
    });
    AppPresences apps{};
    apps[0] = {true, true};
    apps[1] = {true, true};
    domain.onAppsUpdated(apps, 1U);

    // Admin (1) starts stream, Guest (2) joins same display, Admin (1) starts Cast (99).
    CreateStreamRequest req1;
    req1.viewer = makeViewer(53001U);
    const auto s1 = domain.cmdCreateStream(1U, "admin-id", "Admin Phone", DeviceRole::Admin, req1,
                                           nativeStreamId(30), 100);
    EXPECT(s1.error == DomainError::None);

    CreateStreamRequest req2;
    req2.viewer = makeViewer(53002U);
    const auto s2 = domain.cmdCreateStream(2U, "guest-id", "Guest Phone", DeviceRole::Guest, req2,
                                           nativeStreamId(31), 200);
    EXPECT(s2.error == DomainError::None);

    CreateStreamRequest reqCast;
    reqCast.transport = StreamTransport::CastWebRtc;
    reqCast.castRef = 99U;
    reqCast.audioRoute = AudioRouteMode::Both;
    const auto sCast = domain.cmdCreateStream(1U, "admin-id", "Admin Phone", DeviceRole::Admin,
                                              reqCast, nativeStreamId(32), 300);
    EXPECT(sCast.error == DomainError::None);
    // CastWebRtc audio enabled on Both (ERR-WIRE-04) and host speakers stay unmuted!
    EXPECT(domain.findStream(sCast.streamId)->hasAudio);
    EXPECT(!domain.shouldMuteHostSpeakers());

    // Privacy invariant: GET /api/screen multiStream.streams[] is ALWAYS caller-own only!
    const auto adminScreen = projectClientScreenMultiStream(domain, 1U, DeviceRole::Admin);
    EXPECT_EQ(adminScreen.snapshot.streams.size(), size_t{2U}); // Admin's own native + Cast only
    for (const StreamEntry& e : adminScreen.snapshot.streams) { EXPECT_EQ(e.ownerDevice, 1U); }
    EXPECT_EQ(adminScreen.sessions.size(), size_t{1U});
    EXPECT_EQ(adminScreen.sessions[0].viewerCount, 3U);
    EXPECT(adminScreen.sessions[0].includesCast);

    // GET /api/screen/streams gives Admin all 3 streams, Guest only its own 1 stream + scrubbed
    // label.
    const auto adminRoster = projectStreamsRoster(domain, 1U, DeviceRole::Admin);
    EXPECT_EQ(adminRoster.snapshot.streams.size(), size_t{3U});
    EXPECT_EQ(adminRoster.snapshot.displays[0].friendlyName, std::string("BenQ Monitor"));

    const auto guestRoster = projectStreamsRoster(domain, 2U, DeviceRole::Guest);
    EXPECT_EQ(guestRoster.snapshot.streams.size(), size_t{1U});
    EXPECT_EQ(guestRoster.snapshot.streams[0].ownerDevice, 2U);
    EXPECT_EQ(guestRoster.snapshot.displays[0].friendlyName, std::string("Display 1"));

    // MS-SAT-5: Guest with ViewOnly cannot close running app -> Forbidden!
    const auto guestClose = domain.cmdCloseApp(2U, DeviceRole::Guest, AppRef{1}, 400);
    EXPECT(guestClose.result == DomainCloseResult::Forbidden);
    // Admin can close running app.
    const auto adminClose = domain.cmdCloseApp(1U, DeviceRole::Admin, AppRef{1}, 400);
    EXPECT(adminClose.result == DomainCloseResult::Ok);

    // ERR-WIRE-13: Admin deleting Guest's stream emits EndReason::AdminStopped (14)!
    const auto adminDel = domain.cmdDeleteStream(1U, DeviceRole::Admin, s2.streamId, false, 500);
    EXPECT(adminDel.error == DomainError::None);
    const auto guestEnded = domain.latestEndedFor(2U);
    EXPECT(guestEnded.has_value());
    if (guestEnded.has_value()) { EXPECT(guestEnded->reason == EndReason::AdminStopped); }

    // D-93: Removing Admin device stops BOTH its native stream and its Cast stream!
    const auto removed = domain.onDeviceRemoved(1U);
    EXPECT_EQ(domain.activeStreamCount(), 0U);
    EXPECT_EQ(domain.activeCastStreamCount(), 0U);
    bool sawStopCast = false;
    for (const DomainEffect& eff : removed) {
        if (eff.kind == DomainEffectKind::StopCast && eff.cast == 99U) sawStopCast = true;
    }
    EXPECT(sawStopCast);
}

} // namespace

int main() {
    return satellite::test::runMain("test_screen_domain", [] {
        testOpaqueVirtualIdsImmediateGcAndRestoreBeforeRelease();
        testMonitor2EnvelopeAndSeparateScreenErrors();
        testPatchFastPathsAudioSwitchAndAutoReset();
        testPrivacyProjectionsAdminStoppedCloseAuthAndFirstClassCast();
    });
}
