// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure deterministic unit tests (< 1 ms) for the 6 extracted ScreenDomain sub-domains:
// DisplayCatalog, AppSessionState, InputGovernance, StreamNegotiator, EndedStreamLog,
// and LegacyScreenBridge.

#include "core/screen/app_session_state.h"
#include "core/screen/display_catalog.h"
#include "core/screen/ended_stream_log.h"
#include "core/screen/input_governance.h"
#include "core/screen/legacy_screen_bridge.h"
#include "core/screen/screen_domain.h"
#include "core/screen/stream_negotiator.h"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

HostScreen makeHost(uint32_t w = 1920U, uint32_t h = 1080U, uint32_t hz = 60U) {
    HostScreen host{};
    host.width = w;
    host.height = h;
    host.refreshHz = hz;
    host.hasAes = true;
    host.encoders[0] = HostEncoder{VideoCodec::H264, 3840U, 2160U, false, false};
    host.encoders[1] = HostEncoder{VideoCodec::Hevc, 3840U, 2160U, true, false};
    host.encoderCount = 2U;
    return host;
}

HostCapabilitiesState makeCaps() {
    HostCapabilitiesState caps{};
    caps.physicalEnvelope = makeHost(2560U, 1440U, 144U);
    caps.virtualEnvelope = makeHost(3840U, 2160U, 120U);
    caps.virtualEnvelope.displayMode = DisplayStrategy::VirtualCapture;
    caps.rawHostScreen = caps.physicalEnvelope;
    caps.hostSoundAvailable = true;
    caps.hostSoundMaxChannels = 8U;
    caps.virtualDisplayPoolReady = true;
    caps.virtualDisplayDriver.installed = true;
    caps.virtualDisplayDriver.version = "1.0.0";
    caps.virtualDisplayDriver.bundledVersion = "1.0.0";
    caps.maxVirtualDisplays = 4U;
    return caps;
}

ViewerDescriptor makeViewer(uint16_t port = 5000U) {
    ViewerDescriptor v{};
    v.port = port;
    v.displayWidth = 1920U;
    v.displayHeight = 1080U;
    v.displayRefreshHz = 60U;
    v.video[0] = ViewerVideo{VideoCodec::Hevc, 3840U, 2160U, 120U, false, false, false};
    v.video[1] = ViewerVideo{VideoCodec::H264, 3840U, 2160U, 120U, false, false, false};
    v.videoCount = 2U;
    v.runsAes256Gcm = true;
    v.maxAudioChannels = 2U;
    v.liveCodecSwitch = false;
    v.liveAudioSwitch = false;
    return v;
}

void testDisplayCatalogSatP02Ordering() {
    DisplayCatalog catalog;
    HostCapabilitiesState caps = makeCaps();
    caps.physicalMonitorsBlanked = true;

    DisplayDescriptor phys;
    phys.id = "phys:1";
    phys.width = 2560U;
    phys.height = 1440U;
    phys.refreshHz = 144U;
    phys.primary = true;
    catalog.syncPhysicalDisplays({phys});
    CHECK(catalog.primaryPhysicalDisplayId(caps) == "phys:1");

    const std::string v1 = catalog.allocateOpaqueVirtualDisplayId();
    const std::string v2 = catalog.allocateOpaqueVirtualDisplayId();
    CHECK(v1 == "virtual:disp-1");
    CHECK(v2 == "virtual:disp-2");

    catalog.ensureDisplayAttached(v1, DisplaySourceKind::Virtual, 1920U, 1080U, 60U, false);
    catalog.onVirtualDisplayAcquired(v1, 101ULL, 1920U, 1080U, 60U, false);
    catalog.ensureDisplayAttached(v2, DisplaySourceKind::Virtual, 1920U, 1080U, 60U, false);
    catalog.onVirtualDisplayAcquired(v2, 102ULL, 1920U, 1080U, 60U, false);
    CHECK(catalog.activeVirtualDisplayCount() == 2U);

    // Releasing v1 while v2 remains MUST NOT emit RestorePhysicalMonitors.
    DomainEffects eff1;
    bool rel1 = false;
    uint64_t lease1 = 0ULL;
    catalog.detachDisplayAndMaybeGc(caps, v1, eff1, &rel1, &lease1);
    CHECK(rel1 && lease1 == 101ULL);
    CHECK(eff1.size() == 1U && eff1[0].kind == DomainEffectKind::ReleaseVirtualDisplay);
    CHECK(catalog.find(v1) == nullptr);

    // Releasing last virtual display v2 while blanked MUST emit RestorePhysicalMonitors
    // STRICTLY BEFORE ReleaseVirtualDisplay (SAT-P0-2).
    DomainEffects eff2;
    bool rel2 = false;
    uint64_t lease2 = 0ULL;
    catalog.detachDisplayAndMaybeGc(caps, v2, eff2, &rel2, &lease2);
    CHECK(rel2 && lease2 == 102ULL);
    CHECK(eff2.size() == 2U);
    CHECK(eff2[0].kind == DomainEffectKind::RestorePhysicalMonitors);
    CHECK(eff2[1].kind == DomainEffectKind::ReleaseVirtualDisplay);
    CHECK(catalog.find(v2) == nullptr);
}

void testAppSessionStateCloseAndExitGrace() {
    AppSessionState state(5'000'000ULL);
    state.setOnGameExit(OnGameExit::Stop);
    state.setExitGraceUs(5'000'000ULL);

    AppPresences pres{};
    pres[DESKTOP_APP] = {true, false};
    pres[1U] = {true, true};

    DomainEffects effects;
    bool endedStreams = false;
    auto endFn = [&](std::optional<AppRef>) {
        endedStreams = true;
        return false;
    };
    state.onAppsUpdated(pres, 1U, effects, endFn);
    state.makeCurrentApp(1U, 1'000'000ULL, effects);
    CHECK(state.currentApp() == AppRef{1U});

    // App disappears without user close -> enters D-99 exit grace; first tick arms deadline.
    pres[1U].running = false;
    state.onAppsUpdated(pres, 2U, effects, endFn);
    CHECK(!endedStreams);
    CHECK(state.nextDueUs().has_value() && *state.nextDueUs() == 0ULL);
    state.onTick(2'000'000ULL, effects, endFn);
    CHECK(!endedStreams);
    CHECK(state.nextDueUs().has_value() && *state.nextDueUs() == 7'000'000ULL);

    // Advance past grace deadline -> EndStream callback fires.
    const auto dueUs = state.nextDueUs();
    CHECK(dueUs.has_value());
    if (dueUs) { state.onTick(*dueUs + 1ULL, effects, endFn); }
    CHECK(endedStreams);

    // Close refusal immediately transitions Closing -> StillRunning without waiting closeWaitUs.
    pres[1U].running = true;
    state.onAppsUpdated(pres, 3U, effects, endFn);
    state.makeCurrentApp(1U, 10'000'000ULL, effects);
    DomainEffects closeEff;
    const auto flags = state.beginClose(1U, 10'000'000ULL, /*force=*/false, closeEff);
    CHECK(flags.changed);
    CHECK(state.closeStates()[1U] == AppCloseState::Closing);
    CHECK(state.onAppCloseRefused(1U));
    CHECK(state.closeStates()[1U] == AppCloseState::StillRunning);
}

void testInputGovernancePanicMuteAndMsSat5() {
    InputGovernance gov;
    HostCapabilitiesState caps = makeCaps();
    caps.autoApproveGuestGamepad = true;

    ManagedStream adminMs;
    adminMs.entry.streamId = 1U;
    adminMs.entry.ownerDevice = 10U;
    adminMs.entry.ownerRole = DeviceRole::Admin;
    adminMs.entry.inputPolicy = gov.defaultInputPolicyFor(caps, DeviceRole::Admin);
    adminMs.entry.prePanicMode = adminMs.entry.inputPolicy.mode;

    ManagedStream guestMs;
    guestMs.entry.streamId = 2U;
    guestMs.entry.ownerDevice = 20U;
    guestMs.entry.ownerRole = DeviceRole::Guest;
    guestMs.entry.inputPolicy = gov.defaultInputPolicyFor(caps, DeviceRole::Guest);
    guestMs.entry.prePanicMode = guestMs.entry.inputPolicy.mode;

    std::vector<ManagedStream> streams = {adminMs, guestMs};

    // MS-SAT-5: Guest with GamepadOnly cannot close app when Admin is present; Admin can.
    CHECK(InputGovernance::canCloseApp(10U, DeviceRole::Admin, streams));
    CHECK(!InputGovernance::canCloseApp(20U, DeviceRole::Guest, streams));

    // Guest cannot invoke panic mute.
    DomainEffects eff;
    bool changed = false;
    CHECK(gov.applyPanicMute(DeviceRole::Guest, true, streams, eff, changed) ==
          DomainError::Forbidden);

    // Admin panic mute snapshots guest prePanicMode and mutes guest only.
    CHECK(gov.applyPanicMute(DeviceRole::Admin, true, streams, eff, changed) == DomainError::None);
    CHECK(changed && gov.panicMutedGuests());
    CHECK(streams[0].entry.inputPolicy.mode == InputControlMode::Interactive);
    CHECK(streams[1].entry.inputPolicy.mode == InputControlMode::ViewOnly);
    CHECK(streams[1].entry.prePanicMode == InputControlMode::GamepadOnly);

    // Unmuting restores guest prePanicMode.
    CHECK(gov.applyPanicMute(DeviceRole::Admin, false, streams, eff, changed) == DomainError::None);
    CHECK(changed && !gov.panicMutedGuests());
    CHECK(streams[1].entry.inputPolicy.mode == InputControlMode::GamepadOnly);
}

void testStreamNegotiatorPatchAndConvergencePlan() {
    DisplayCatalog catalog;
    HostCapabilitiesState caps = makeCaps();
    DisplayDescriptor d1;
    d1.id = "phys:1";
    d1.width = 2560U;
    d1.height = 1440U;
    d1.refreshHz = 144U;
    d1.primary = true;
    DisplayDescriptor d2;
    d2.id = "phys:2";
    d2.width = 1920U;
    d2.height = 1080U;
    d2.refreshHz = 60U;
    d2.primary = false;
    catalog.syncPhysicalDisplays({d1, d2});

    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(caps);
    domain.syncPhysicalDisplays({d1, d2});

    CreateStreamRequest req;
    req.transport = StreamTransport::NativeUdp;
    req.displayMode = DisplayRequestMode::Attach;
    req.targetDisplayId = "phys:2";
    req.audioRoute = AudioRouteMode::Both;
    req.viewer = makeViewer(5000U);

    const auto created =
        domain.cmdCreateStream(1U, "dev-1", "Laptop", DeviceRole::Admin, req, 100U, 1'000ULL);
    CHECK(created.error == DomainError::None);

    // ConvergencePlan reflects non-primary attach, Both audio route (unmuted host speakers), etc.
    const ConvergencePlan plan = domain.convergencePlan();
    CHECK(plan.videoStreams.size() == 1U);
    CHECK(plan.videoStreams[0].nonPrimaryAttach);
    CHECK(plan.videoStreams[0].captureDisplayId == "phys:2");
    CHECK(plan.videoStreams[0].effectiveDisplayStrategy == DisplayStrategy::PhysicalMirror);
    CHECK(!plan.muteHostSpeakers);
    CHECK(plan.keepHostAwake);

    // Fast Path 1: bitrate cap change only -> keeps same streamId.
    PatchStreamRequest p1;
    QuickSettings qs1;
    qs1.maxBitrateKbps = 15000U;
    p1.quickSettings = qs1;
    const auto r1 = domain.cmdPatchStream(1U, DeviceRole::Admin, 100U, p1, 101U, 2'000ULL);
    CHECK(r1.error == DomainError::None && r1.fastPath == 1U && r1.streamId == 100U);

    // Fast Path 3: codec switch when liveCodecSwitch == false -> replaces streamId.
    PatchStreamRequest p3;
    QuickSettings qs3;
    qs3.codec = CodecPreference::H264;
    p3.quickSettings = qs3;
    const auto r3 = domain.cmdPatchStream(1U, DeviceRole::Admin, 100U, p3, 102U, 3'000ULL);
    CHECK(r3.error == DomainError::None && r3.fastPath == 3U && r3.streamId == 102U &&
          r3.replacedStreamId == 100U);
}

void testEndedStreamLogAndLegacyBridge() {
    EndedStreamLog log;
    log.record(1U, 42U, EndReason::TakenOver, EndedWhat::Picture, AppRef{2U}, 7U);
    CHECK(log.records().size() == 1U);
    CHECK(log.namesApp(2U));
    const auto latest = log.latestFor(1U);
    CHECK(latest.has_value() && latest->reason == EndReason::TakenOver && latest->epoch == 0U);

    log.stampEpoch(9U);
    const auto stamped = log.latestFor(1U);
    CHECK(stamped.has_value() && stamped->epoch == 9U);
    CHECK(log.clearForDevice(1U));
    CHECK(!log.latestFor(1U).has_value());

    // LegacyScreenBridge takeover through ScreenDomain preserves single-picture takeover semantics.
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    domain.setCapabilities(makeCaps());
    AppPresences pres{};
    pres[DESKTOP_APP] = {true, false};
    domain.onAppsUpdated(pres, 1U);

    ScreenPut w1;
    w1.app = DESKTOP_APP;
    w1.video = PictureTarget::Self;
    w1.audio = SoundTarget::Picture;
    w1.viewer = makeViewer(5001U);
    const auto o1 = domain.cmdLegacyPut(1U, "d1", "One", DeviceRole::Admin, w1, 10U, 1000ULL);
    CHECK(o1.result == PutResult::Ok);
    const Place dev1{Place::Kind::Device, 1U};
    CHECK(domain.legacyPicturePlace() == dev1);

    ScreenPut w2;
    w2.video = PictureTarget::Self;
    w2.viewer = makeViewer(5002U);
    const auto o2 = domain.cmdLegacyPut(2U, "d2", "Two", DeviceRole::Admin, w2, 11U, 2000ULL);
    CHECK(o2.result == PutResult::Ok);
    const Place dev2{Place::Kind::Device, 2U};
    CHECK(domain.legacyPicturePlace() == dev2);
    const auto ended1 = domain.latestEndedFor(1U);
    CHECK(ended1.has_value() && ended1->reason == EndReason::TakenOver);
}

} // namespace

int main() {
    try {
        testDisplayCatalogSatP02Ordering();
        testAppSessionStateCloseAndExitGrace();
        testInputGovernancePanicMuteAndMsSat5();
        testStreamNegotiatorPatchAndConvergencePlan();
        testEndedStreamLogAndLegacyBridge();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_screen_subdomains: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
