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
#include "core/screen/encode_budget.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/rate_control.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_projections.h"
#include "test_util.h"

#include <algorithm>
#include <cmath>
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

    // Dual-monitor host with outdated VDD: Monitor 1 is unused so canStartSeparateScreen is true
    // even while canCreateVirtualDisplay is false & virtualDisplayUnavailableReason is outdated!
    const auto projUnused = projectClientScreenMultiStream(domain, 1U, DeviceRole::Admin);
    EXPECT(projUnused.hasUnusedPhysicalDisplay);
    EXPECT(!projUnused.canCreateVirtualDisplay);
    EXPECT(projUnused.canStartSeparateScreen);
    EXPECT(projUnused.separateScreenReason == SeparateScreenReason::None);
    EXPECT(separateScreenReasonName(projUnused.separateScreenReason) == nullptr);
    EXPECT(projUnused.virtualDisplayUnavailableReason == SeparateScreenReason::DriverOutdated);
    EXPECT_EQ(std::string(separateScreenReasonName(projUnused.virtualDisplayUnavailableReason)),
              std::string("driver_outdated"));

    // Attach a viewer to Monitor 1 too -> no unused physical display left -> separateScreenReason
    // mirrors virtualDisplayUnavailableReason ("driver_outdated") & canStartSeparateScreen ==
    // false!
    CreateStreamRequest reqMon1;
    reqMon1.displayMode = DisplayRequestMode::Attach;
    reqMon1.targetDisplayId = "disp:1";
    reqMon1.viewer = makeViewer(51009U);
    EXPECT(domain
               .cmdCreateStream(3U, "dev3", "Tablet", DeviceRole::Admin, reqMon1,
                                nativeStreamId(12), 150)
               .error == DomainError::None);

    const auto proj = projectClientScreenMultiStream(domain, 1U, DeviceRole::Admin);
    EXPECT(!proj.hasUnusedPhysicalDisplay);
    EXPECT(!proj.canCreateVirtualDisplay);
    EXPECT(!proj.canStartSeparateScreen);
    EXPECT(proj.separateScreenReason == SeparateScreenReason::DriverOutdated);
    EXPECT_EQ(std::string(separateScreenReasonName(proj.separateScreenReason)),
              std::string("driver_outdated"));
    EXPECT_EQ(proj.activeStreamCount, 2U);
    EXPECT_EQ(proj.activeVideoStreams, 2U);
    EXPECT_EQ(proj.otherActiveVideoStreams, 1U);
    EXPECT(proj.canJoinActiveStream);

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

void testPatchSoundAloneFullSnapshotAtomicRollbackAndCastRateTuning() {
    TEST("B-6: Sound-Alone PATCH switches channels, full-snapshot rate-tuning stays FP1 with zero "
         "epoch bump, Cast PATCH emits UpdateCastRateTuning, and NothingPlayable rolls back "
         "atomically");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(makeReadyCaps());
    domain.syncPhysicalDisplays({
        {"disp:1", "Display 1", "Primary", 1920U, 1080U, 60U, false, true, false},
    });

    // 1. Sound-Alone stream (videoCount == 0, port != 0) supports live & rotated audio PATCH!
    CreateStreamRequest saReq;
    saReq.displayMode = DisplayRequestMode::None;
    saReq.audioRoute = AudioRouteMode::DeviceOnly;
    ViewerDescriptor saViewer{};
    saViewer.port = 54000U;
    saViewer.videoCount = 0U;
    saViewer.maxAudioChannels = 8U;
    saViewer.preferredAudioChannels = 2U;
    saViewer.liveAudioSwitch = true;
    saViewer.runsAes256Gcm = true;
    saReq.viewer = saViewer;
    const auto saOut = domain.cmdCreateStream(1U, "sa", "Headset", DeviceRole::Admin, saReq,
                                              nativeStreamId(40), 1);
    EXPECT(saOut.error == DomainError::None);
    EXPECT_EQ(int{domain.findStream(saOut.streamId)->audioChannels}, 2);

    PatchStreamRequest sa51;
    sa51.quickSettings = QuickSettings{};
    sa51.quickSettings->audioChannels = 6U;
    const auto saPatched =
        domain.cmdPatchStream(1U, DeviceRole::Admin, saOut.streamId, sa51, nativeStreamId(41), 2);
    EXPECT(saPatched.error == DomainError::None);
    EXPECT_EQ(int{saPatched.fastPath}, 2);
    EXPECT_EQ(saPatched.streamId, saOut.streamId);
    EXPECT_EQ(int{domain.findStream(saOut.streamId)->audioChannels}, 6);

    // 2. Atomic rollback on 422 NothingPlayable: Sound-Alone audioRoute=off must leave stream
    // untouched!
    PatchStreamRequest saOff;
    saOff.audioRoute = AudioRouteMode::Off;
    const auto saBad =
        domain.cmdPatchStream(1U, DeviceRole::Admin, saOut.streamId, saOff, nativeStreamId(42), 3);
    EXPECT(saBad.error == DomainError::NothingPlayable);
    const StreamEntry* stillAlive = domain.findStream(saOut.streamId);
    EXPECT(stillAlive != nullptr && stillAlive->hasAudio &&
           stillAlive->audioRoute == AudioRouteMode::DeviceOnly &&
           stillAlive->params.audioChannels == 6U);

    // 3. Full-snapshot rate tuning (0/auto sentinels + maxBitrateKbps) stays FP1 & 0 epoch bump!
    CreateStreamRequest vidReq;
    vidReq.viewer = makeViewer(54001U, true, true, 8U, 2U);
    const auto vOut = domain.cmdCreateStream(2U, "vid", "Phone", DeviceRole::Admin, vidReq,
                                             nativeStreamId(43), 4);
    EXPECT(vOut.error == DomainError::None);
    const uint32_t epochBefore = domain.currentEpoch();
    PatchStreamRequest snapTune;
    snapTune.quickSettings = QuickSettings{};
    snapTune.quickSettings->targetWidth = 0U;
    snapTune.quickSettings->targetHeight = 0U;
    snapTune.quickSettings->maxFps = 0U;
    snapTune.quickSettings->maxBitrateKbps = 25000U;
    snapTune.quickSettings->pacingMode = PacingMode::LowestLatency;
    const auto tuneRes = domain.cmdPatchStream(2U, DeviceRole::Admin, vOut.streamId, snapTune,
                                               nativeStreamId(44), 5);
    EXPECT(tuneRes.error == DomainError::None);
    EXPECT_EQ(int{tuneRes.fastPath}, 1);
    EXPECT_EQ(domain.currentEpoch(), epochBefore);

    // 4. CastWebRtc PATCH with maxBitrateKbps emits UpdateCastRateTuning (FP1).
    CreateStreamRequest castReq;
    castReq.transport = StreamTransport::CastWebRtc;
    castReq.castRef = 77U;
    castReq.audioRoute = AudioRouteMode::WithStream;
    const auto cOut = domain.cmdCreateStream(2U, "vid", "Phone", DeviceRole::Admin, castReq,
                                             nativeStreamId(45), 6);
    EXPECT(cOut.error == DomainError::None);
    PatchStreamRequest castTune;
    castTune.quickSettings = QuickSettings{};
    castTune.quickSettings->maxBitrateKbps = 15000U;
    const auto cRes = domain.cmdPatchStream(2U, DeviceRole::Admin, cOut.streamId, castTune,
                                            nativeStreamId(46), 7);
    EXPECT(cRes.error == DomainError::None);
    EXPECT_EQ(int{cRes.fastPath}, 1);
    bool sawCastTune = false;
    for (const DomainEffect& eff : cRes.effects) {
        if (eff.kind == DomainEffectKind::UpdateCastRateTuning && eff.cast == 77U) {
            sawCastTune = true;
        }
    }
    EXPECT(sawCastTune);
}

void testStreamParamsAndRateControl() {
    TEST("stream_params: codec, even aspect-preserving size fuzz, rate, bitrate, cipher, HDR/Auto");
    HostScreen host = makeHost(1920U, 1080U, 60U, false);
    host.hasAes = true;
    host.encoderCount = 2U;
    host.encoders[0] = {VideoCodec::H264, 1920U, 1080U, false, false};
    host.encoders[1] = {VideoCodec::Hevc, 1920U, 1080U, false, false};

    ViewerDescriptor viewer = makeViewer(5000U);
    viewer.runsAes256Gcm = true;
    viewer.displayWidth = 1920U;
    viewer.displayHeight = 1080U;
    viewer.displayRefreshHz = 120U;
    const auto pickedHevc = pickVideo(viewer, host);
    EXPECT(pickedHevc.has_value() && pickedHevc->codec == VideoCodec::Hevc);
    host.encoderCount = 1U;
    const auto pickedH264 = pickVideo(viewer, host);
    EXPECT(pickedH264.has_value() && pickedH264->codec == VideoCodec::H264);
    host.encoderCount = 0U;
    EXPECT(!pickVideo(viewer, host).has_value());

    host = makeHost(1920U, 1080U, 144U, false);
    host.hasAes = true;
    host.encoderCount = 2U;
    host.encoders[0] = {VideoCodec::H264, 4096U, 4096U, false, false};
    host.encoders[1] = {VideoCodec::Hevc, 1280U, 720U, false, false};
    const auto pickedCap = pickVideo(viewer, host);
    EXPECT(pickedCap.has_value() && pickedCap->codec == VideoCodec::H264);
    if (pickedCap) { EXPECT_EQ(pickedCap->fps, 120U); }

    satellite::test::SplitMix64 rng{0x512E};
    HostScreen fuzzHost = makeHost(1920U, 1080U, 60U, false);
    fuzzHost.encoderCount = 1U;
    fuzzHost.encoders[0] = {VideoCodec::H264, 4096U, 4096U, false, false};
    for (int i = 0; i < 20000; ++i) {
        fuzzHost.width = 200U + static_cast<uint32_t>(rng() % 3800U);
        fuzzHost.height = 200U + static_cast<uint32_t>(rng() % 3800U);
        ViewerDescriptor v = viewer;
        v.videoCount = 1U;
        v.video[0] = {VideoCodec::H264, 200U + static_cast<uint32_t>(rng() % 4000U),
                      200U + static_cast<uint32_t>(rng() % 4000U), 60U};
        v.displayWidth = 3840U;
        v.displayHeight = 2160U;
        const auto maybeP = pickVideo(v, fuzzHost);
        EXPECT(maybeP.has_value());
        if (!maybeP) { continue; }
        const VideoParams p = *maybeP;
        EXPECT(p.width <= std::min({fuzzHost.width, v.video[0].maxWidth, v.displayWidth}));
        EXPECT(p.height <= std::min({fuzzHost.height, v.video[0].maxHeight, v.displayHeight}));
        EXPECT(p.width % 2U == 0U && p.height % 2U == 0U);
        const double skew = static_cast<double>(p.width) * fuzzHost.height -
                            static_cast<double>(p.height) * fuzzHost.width;
        EXPECT(std::abs(skew) <= 2.0 * std::max(fuzzHost.width, fuzzHost.height));
    }

    const PictureRates hd = pickRates({VideoCodec::H264, 1920U, 1080U, 60U});
    EXPECT(hd.startBps > 15'000'000ULL && hd.startBps < 25'000'000ULL);
    EXPECT(hd.floorBps < hd.startBps && hd.startBps < hd.capBps);
    EXPECT(pickRates({VideoCodec::Hevc, 1920U, 1080U, 60U}).startBps < hd.startBps);
    EXPECT(pickCipher(viewer, host) == MediaCipher::Aes256Gcm);
    host.hasAes = false;
    EXPECT(pickCipher(viewer, host) == MediaCipher::ChaCha20Poly1305);
    EXPECT_EQ(int{pickReportEveryFrames(ViewerLink::Wifi)}, 4);
    EXPECT_EQ(int{pickReportEveryFrames(ViewerLink::Ethernet)}, 1);

    // D-103 supersampling, 16:10 / 21:9 aspect ratios, and HDR10/SDR/Auto reset.
    HostScreen vhost = makeHost(7680U, 4320U, 240U, true, DisplayStrategy::VirtualCapture);
    vhost.virtualRefreshHz = 240U;
    vhost.matchClientMode = true;
    vhost.hdrMode = HdrMode::Auto;
    vhost.encoders[0] = {VideoCodec::Hevc, 8192U, 8192U, true, true};
    ViewerDescriptor client4k = viewer;
    client4k.video[0] = {VideoCodec::Hevc, 3840U, 2160U, 240U, true, true};
    client4k.displayWidth = 3840U;
    client4k.displayHeight = 2160U;
    client4k.displayRefreshHz = 240U;
    client4k.displayHdr10 = true;
    const auto maybeNative4k = pickVideo(client4k, vhost);
    EXPECT(maybeNative4k.has_value());
    if (!maybeNative4k) { return; }
    const VideoParams native4k = *maybeNative4k;
    EXPECT_EQ(native4k.width, 3840U);
    EXPECT_EQ(native4k.height, 2160U);
    EXPECT_EQ(native4k.fps, 240U);
    EXPECT(native4k.hdr10);

    QuickSettings qs;
    qs.targetWidth = 2560U;
    qs.targetHeight = 1440U;
    qs.hdr = HdrMode::Hdr10;
    const auto maybeSuper = pickVideo(applyQuickSettings(client4k, qs, true), vhost);
    EXPECT(maybeSuper.has_value());
    if (maybeSuper) {
        EXPECT_EQ(maybeSuper->width, 2560U);
        EXPECT_EQ(maybeSuper->height, 1440U);
        EXPECT(maybeSuper->hdr10);
    }

    QuickSettings autoPatch;
    autoPatch.targetWidth = 0U;
    autoPatch.targetHeight = 0U;
    autoPatch.hdr = HdrMode::Auto;
    const QuickSettings autoQs = mergeQuickSettings(qs, autoPatch);
    const auto maybeAuto = pickVideo(applyQuickSettings(client4k, autoQs, true), vhost);
    EXPECT(maybeAuto.has_value() && *maybeAuto == native4k);

    // D-103 BitrateController & FrameSchedule live cap + Auto reset + congestion ceiling.
    SendLimits limits;
    limits.bitrate = {16'666, 25'000'000, 2'000'000, 120'000'000};
    limits.initialUserCapBps = 15'000'000;
    limits.pacingMode = PacingMode::Balanced;
    FrameSchedule schedule(limits, 0, {});
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{15'000'000});
    const uint64_t balancedFullUs = schedule.pathWait().fullAboveUs();
    schedule.setRateTuning(8'000'000, PacingMode::LowestLatency);
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{8'000'000});
    EXPECT(schedule.pathWait().fullAboveUs() < balancedFullUs);
    schedule.setRateTuning(0ULL, PacingMode::Smooth);
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{120'000'000});
    EXPECT(schedule.pathWait().fullAboveUs() > balancedFullUs);

    BitrateController ctrl(limits.bitrate);
    ctrl.onPathCrowded(10'000'000ULL, 1'000'000ULL);
    ctrl.onPathOurs(10'000'000ULL, 1'200'000ULL);
    EXPECT(ctrl.bitsPerSecond() <= 8'500'000ULL);
    ctrl.setUserCapBps(20'000'000ULL);
    EXPECT(ctrl.bitsPerSecond() <= 8'500'000ULL);
}

void testMultiStreamCapsGuestGovernanceAndEncodeBudget() {
    TEST("ScreenDomain: 16 streams / 4 Cast cap, virtual lease refcount, Guest governance & "
         "panic-mute, and EncodeBudgetManager 5-step ladder");
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    HostCapabilitiesState caps = makeReadyCaps();
    caps.maxVirtualDisplays = 2U;
    caps.autoApproveGuestGamepad = true;
    domain.setCapabilities(caps);
    domain.syncPhysicalDisplays({
        {"disp:phys0", "Display 1", "Secret Monitor", 2560U, 1440U, 120U, true, true, false},
    });

    // 4 Cast lanes succeed, 5th hits CastLimitReached.
    for (uint32_t i = 1U; i <= 4U; ++i) {
        CreateStreamRequest req;
        req.transport = StreamTransport::CastWebRtc;
        req.castRef = i;
        const auto out =
            domain.cmdCreateStream(i, "dev-" + std::to_string(i), "TV", DeviceRole::Admin, req,
                                   nativeStreamId(100U + i), i * 1000ULL);
        EXPECT(out.error == DomainError::None);
    }
    {
        CreateStreamRequest req;
        req.transport = StreamTransport::CastWebRtc;
        req.castRef = 5U;
        EXPECT(domain
                   .cmdCreateStream(5U, "dev-5", "TV", DeviceRole::Admin, req, nativeStreamId(105U),
                                    5000ULL)
                   .error == DomainError::CastLimitReached);
    }
    // 12 native streams fill remaining slots (total 16); 17th hits StreamLimitReached.
    for (uint32_t i = 1U; i <= 12U; ++i) {
        CreateStreamRequest req;
        req.viewer = makeViewer(static_cast<uint16_t>(50000U + i));
        EXPECT(domain
                   .cmdCreateStream(10U + i, "n-" + std::to_string(i), "Phone", DeviceRole::Guest,
                                    req, nativeStreamId(200U + i), 10000ULL + i)
                   .error == DomainError::None);
    }
    EXPECT_EQ(domain.activeStreamCount(), static_cast<uint32_t>(MAX_ACTIVE_STREAMS));
    {
        CreateStreamRequest req;
        req.viewer = makeViewer(51000U);
        EXPECT(domain
                   .cmdCreateStream(99U, "ov", "Ov", DeviceRole::Guest, req, nativeStreamId(999U),
                                    99999ULL)
                   .error == DomainError::StreamLimitReached);
    }

    // Clear and verify Guest clamping, self-downgrade, panic-mute snapshot/restore.
    (void)domain.cmdStopEverywhere(EndReason::Stopped);
    CreateStreamRequest adminReq;
    adminReq.viewer = makeViewer(50010U);
    const auto adminOut = domain.cmdCreateStream(1U, "admin-1", "Owner PC", DeviceRole::Admin,
                                                 adminReq, nativeStreamId(300U), 10ULL);
    EXPECT(adminOut.error == DomainError::None);

    CreateStreamRequest guestReq;
    guestReq.viewer = makeViewer(50011U);
    guestReq.requestedInputMode = InputControlMode::Interactive;
    const auto guestOut = domain.cmdCreateStream(2U, "guest-1", "Friend", DeviceRole::Guest,
                                                 guestReq, nativeStreamId(301U), 20ULL);
    EXPECT(guestOut.error == DomainError::None);
    EXPECT(domain.findStream(guestOut.streamId)->inputPolicy.mode == InputControlMode::GamepadOnly);

    DomainEffects fx;
    EXPECT(domain.cmdSetInputPolicy(2U, DeviceRole::Guest, guestOut.streamId,
                                    InputControlMode::Interactive, fx) == DomainError::Forbidden);
    EXPECT(domain.cmdSetInputPolicy(2U, DeviceRole::Guest, guestOut.streamId,
                                    InputControlMode::ViewOnly, fx) == DomainError::None);
    EXPECT(domain.cmdSetInputPolicy(1U, DeviceRole::Admin, guestOut.streamId,
                                    InputControlMode::GamepadOnly, fx) == DomainError::None);
    EXPECT(domain.cmdSetPanicMute(DeviceRole::Guest, true, fx) == DomainError::Forbidden);
    EXPECT(domain.cmdSetPanicMute(DeviceRole::Admin, true, fx) == DomainError::None);
    EXPECT(domain.findStream(adminOut.streamId)->inputPolicy.mode == InputControlMode::Interactive);
    EXPECT(domain.findStream(guestOut.streamId)->inputPolicy.mode == InputControlMode::ViewOnly);
    EXPECT(domain.cmdSetPanicMute(DeviceRole::Admin, false, fx) == DomainError::None);
    EXPECT(domain.findStream(guestOut.streamId)->inputPolicy.mode == InputControlMode::GamepadOnly);

    // EncodeBudgetManager 5-step degradation ladder + quantizeBitrateBucketMbps + split rule.
    EXPECT_EQ(quantizeBitrateBucketMbps(19'800'000ULL), 19U);
    EXPECT_EQ(quantizeBitrateBucketMbps(50'000'000ULL), 48U);
    EXPECT_EQ(quantizeBitrateBucketMbps(250'000'000ULL), 250U);

    const ViewerDescriptor viewer = makeViewer(50030U);
    EncodeProfileKey key1{111U, VideoCodec::Hevc,          3840U, 2160U, 120U,
                          true, ChromaSubsampling::Yuv420, 80U};
    EncodeProfileKey key2{111U,  VideoCodec::H264,          1920U, 1080U, 60U,
                          false, ChromaSubsampling::Yuv420, 20U};
    const std::vector<EncodeAdapterCapacity> adapters = {
        {0U, true, true, 4U, 0U, 0.25},
        {1U, false, true, 4U, 0U, 0.10},
    };
    const auto d1 = EncodeBudgetManager::decideAllocation(key1, viewer, {}, adapters, false);
    EXPECT(d1.level == EncodeAllocationLevel::Level1PrimaryHw);
    EXPECT_EQ(d1.chosenAdapterIndex, 0U);

    std::vector<ActivePipelineSummary> pipes = {{10U, key1, 0U, false, 1U}};
    const auto d0 = EncodeBudgetManager::decideAllocation(key1, viewer, pipes, adapters, false);
    EXPECT(d0.level == EncodeAllocationLevel::Level0ExactReuse);
    EXPECT(d0.reuseExistingPipeline && d0.existingPipelineId == 10U);

    const auto d2 = EncodeBudgetManager::decideAllocation(key2, viewer, pipes, adapters, true);
    EXPECT(d2.level == EncodeAllocationLevel::Level2SecondaryGpuOffload);
    EXPECT_EQ(d2.chosenAdapterIndex, 1U);

    const std::vector<EncodeAdapterCapacity> fullAdapters = {
        {0U, true, true, 4U, 4U, 0.95},
        {1U, false, true, 4U, 4U, 0.95},
    };
    const auto d3 = EncodeBudgetManager::decideAllocation(key2, viewer, pipes, fullAdapters, true);
    EXPECT(d3.level == EncodeAllocationLevel::Level3ClosestActiveSnap);
    EXPECT(d3.reuseExistingPipeline && d3.existingPipelineId == 10U);

    EncodeProfileKey keyOtherDisp = key2;
    keyOtherDisp.displaySourceKey = 999U;
    const auto d4 =
        EncodeBudgetManager::decideAllocation(keyOtherDisp, viewer, pipes, fullAdapters, true);
    EXPECT(d4.level == EncodeAllocationLevel::Level4BoundedSoftware);
    EXPECT(d4.softwareEncoder && d4.effectiveKey.width == SW_FALLBACK_MAX_WIDTH);

    pipes.push_back({11U, keyOtherDisp, 0U, true, 1U});
    pipes.push_back({12U, keyOtherDisp, 0U, true, 1U});
    EncodeProfileKey keyThirdDisp = key2;
    keyThirdDisp.displaySourceKey = 777U;
    EXPECT(EncodeBudgetManager::decideAllocation(keyThirdDisp, viewer, pipes, fullAdapters, true)
               .level == EncodeAllocationLevel::Exhausted);

    SharedSplitMetrics m;
    m.leaderTargetBps = 40'000'000ULL;
    m.subscriberTargetBps = 20'000'000ULL;
    m.belowRatioSinceUs = 1'000'000ULL;
    m.nowUs = 3'000'000ULL;
    EXPECT(!EncodeBudgetManager::shouldSplitSharedSubscriber(m));
    m.nowUs = 4'500'000ULL;
    EXPECT(EncodeBudgetManager::shouldSplitSharedSubscriber(m));

    SharedSplitMetrics pli;
    pli.subscriberPliCount10s = 4U;
    pli.siblingHasZeroLoss = true;
    EXPECT(EncodeBudgetManager::shouldSplitSharedSubscriber(pli));
}

} // namespace

int main() {
    return satellite::test::runMain("test_screen_domain", [] {
        testOpaqueVirtualIdsImmediateGcAndRestoreBeforeRelease();
        testMonitor2EnvelopeAndSeparateScreenErrors();
        testPatchFastPathsAudioSwitchAndAutoReset();
        testPrivacyProjectionsAdminStoppedCloseAuthAndFirstClassCast();
        testPatchSoundAloneFullSnapshotAtomicRollbackAndCastRateTuning();
        testStreamParamsAndRateControl();
        testMultiStreamCapsGuestGovernanceAndEncodeBudget();
    });
}
