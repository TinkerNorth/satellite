// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/encode_budget.h"
#include "core/screen/stream_registry.h"
#include "test_util.h"

using namespace satellite::screen;

namespace {

HostScreen makeHostScreen() {
    HostScreen host;
    host.width = 2560;
    host.height = 1440;
    host.refreshHz = 120;
    host.hasAes = true;
    host.hdr10 = true;
    host.encoderCount = 2;
    host.encoders[0] = HostEncoder{VideoCodec::Hevc, 3840, 2160, true, false};
    host.encoders[1] = HostEncoder{VideoCodec::H264, 3840, 2160, false, false};
    return host;
}

ViewerDescriptor makeViewer(uint16_t port = 50000, bool hdr10 = false) {
    ViewerDescriptor v;
    v.port = port;
    v.salt.fill(0x5A);
    v.videoCount = 2;
    v.video[0] = ViewerVideo{VideoCodec::Hevc, 3840, 2160, 120, hdr10, false, true};
    v.video[1] = ViewerVideo{VideoCodec::H264, 1920, 1080, 60, false, false, true};
    v.displayWidth = 1920;
    v.displayHeight = 1080;
    v.displayRefreshHz = 60;
    v.displayHdr10 = hdr10;
    v.maxAudioChannels = 6;
    v.runsAes256Gcm = true;
    v.link = ViewerLink::Ethernet;
    return v;
}

DisplayDescriptor makePhysDisplay(const std::string& id, const std::string& friendly,
                                  bool primary = true) {
    DisplayDescriptor d;
    d.id = id;
    d.label = "Display 1";
    d.friendlyName = friendly;
    d.width = 2560;
    d.height = 1440;
    d.refreshHz = 120;
    d.hdr10 = true;
    d.primary = primary;
    d.isVirtual = false;
    return d;
}

} // namespace

static void test_sixteen_streams_and_cast_cap() {
    TEST("StreamRegistry: allows up to 16 active streams and 4 concurrent Cast lanes");
    ScreenEpoch epoch(1);
    StreamRegistry reg(epoch);
    reg.setHostScreen(makeHostScreen());
    reg.syncPhysicalDisplays({makePhysDisplay("disp:phys0", "ASUS ROG PG27AQDM", true)});

    // 4 Cast lanes succeed, 5th hits CastLimitReached.
    for (uint32_t i = 1; i <= 4; ++i) {
        CreateStreamRequest req;
        req.transport = StreamTransport::CastWebRtc;
        req.castRef = i;
        req.displayMode = DisplayRequestMode::Auto;
        req.audioRoute = AudioRouteMode::WithStream;
        const auto out =
            reg.createStream(i, "dev-" + std::to_string(i), "TV " + std::to_string(i),
                             DeviceRole::Admin, req, 100 + i, static_cast<uint64_t>(i) * 1000ULL);
        EXPECT_EQ(out.error, RegistryError::None);
    }
    {
        CreateStreamRequest req;
        req.transport = StreamTransport::CastWebRtc;
        req.castRef = 5;
        const auto out = reg.createStream(5, "dev-5", "TV 5", DeviceRole::Admin, req, 105, 5000);
        EXPECT_EQ(out.error, RegistryError::CastLimitReached);
    }

    // Remaining 12 slots filled by native streams -> total 16; 17th hits StreamLimitReached.
    for (uint32_t i = 1; i <= 12; ++i) {
        CreateStreamRequest req;
        req.transport = StreamTransport::NativeUdp;
        req.viewer = makeViewer(static_cast<uint16_t>(50000 + i));
        const auto out = reg.createStream(10 + i, "native-" + std::to_string(i), "Phone",
                                          DeviceRole::Guest, req, 200 + i, 10000 + i);
        EXPECT_EQ(out.error, RegistryError::None);
    }
    EXPECT_EQ(reg.activeStreamCount(), MAX_ACTIVE_STREAMS);
    {
        CreateStreamRequest req;
        req.transport = StreamTransport::NativeUdp;
        req.viewer = makeViewer(51000);
        const auto out =
            reg.createStream(99, "overflow", "Overflow", DeviceRole::Guest, req, 999, 99999);
        EXPECT_EQ(out.error, RegistryError::StreamLimitReached);
    }
}

static void test_virtual_lease_refcount_and_limit() {
    TEST("StreamRegistry: virtual display lease stays alive while sibling viewer attached + 409 "
         "limit");
    ScreenEpoch epoch(1);
    StreamRegistry reg(epoch);
    reg.setHostScreen(makeHostScreen());
    reg.setConfig(StreamRegistryConfig{2U, true, true});
    reg.syncPhysicalDisplays({makePhysDisplay("disp:phys0", "DELL U2723QE", true)});

    // Client A creates virtual display #1.
    CreateStreamRequest reqA;
    reqA.displayMode = DisplayRequestMode::CreateVirtual;
    reqA.viewer = makeViewer(50001, true);
    const auto outA = reg.createStream(1, "client-a", "Deck A", DeviceRole::Admin, reqA, 1001, 10);
    EXPECT_EQ(outA.error, RegistryError::None);
    EXPECT(outA.needsVirtualDisplayCreate);
    reg.bindVirtualDisplayLease(outA.displaySourceId, 777U, 1920, 1080, 120, true);
    reg.markVirtualDisplayFirstFrame(outA.displaySourceId);

    // Client B attaches to Client A's virtual display (Topology A on virtual).
    CreateStreamRequest reqB;
    reqB.displayMode = DisplayRequestMode::Attach;
    reqB.targetDisplayId = outA.displaySourceId;
    reqB.viewer = makeViewer(50002, false);
    const auto outB = reg.createStream(2, "client-b", "Phone B", DeviceRole::Guest, reqB, 1002, 20);
    EXPECT_EQ(outB.error, RegistryError::None);
    EXPECT_EQ(outB.displaySourceId, outA.displaySourceId);
    EXPECT(reg.shouldBlankPhysicalMonitors());
    EXPECT(!reg.canResetDisplayMode(outA.displaySourceId));

    // Client A leaves -> Client B is still attached so lease MUST NOT be released!
    const auto delA = reg.deleteStream(1, DeviceRole::Admin, 1001, EndReason::Stopped);
    EXPECT_EQ(delA.error, RegistryError::None);
    EXPECT(!delA.releaseVirtualDisplay);
    EXPECT(!reg.canResetDisplayMode(outA.displaySourceId));

    // Client C creates virtual display #2; Client D hits maxVirtualDisplays=2 with fallback.
    CreateStreamRequest reqC;
    reqC.displayMode = DisplayRequestMode::CreateVirtual;
    reqC.viewer = makeViewer(50003);
    const auto outC = reg.createStream(3, "client-c", "iPad C", DeviceRole::Guest, reqC, 1003, 30);
    EXPECT_EQ(outC.error, RegistryError::None);
    reg.bindVirtualDisplayLease(outC.displaySourceId, 888U, 1920, 1080, 60, false);

    CreateStreamRequest reqD;
    reqD.displayMode = DisplayRequestMode::CreateVirtual;
    reqD.viewer = makeViewer(50004);
    const auto outD = reg.createStream(4, "client-d", "Phone D", DeviceRole::Guest, reqD, 1004, 40);
    EXPECT_EQ(outD.error, RegistryError::VirtualDisplayLimitReached);
    EXPECT_EQ(outD.maxVirtualDisplays, 2U);
    EXPECT_EQ(outD.fallbackAttachDisplayId, std::string("disp:phys0"));

    // Client B leaves -> attachCount hits 0 -> NOW lease 777 is released!
    const auto delB = reg.deleteStream(2, DeviceRole::Guest, 1002, EndReason::Stopped);
    EXPECT_EQ(delB.error, RegistryError::None);
    EXPECT(delB.releaseVirtualDisplay);
    EXPECT_EQ(delB.releasedVirtualLeaseId, 777U);
    EXPECT(reg.canResetDisplayMode(outA.displaySourceId));
}

static void test_guest_governance_isolation_and_panic_mute() {
    TEST("StreamRegistry: Guest least-privilege, privacy isolation, self-downgrade, panic-mute");
    ScreenEpoch epoch(1);
    StreamRegistry reg(epoch);
    reg.setHostScreen(makeHostScreen());
    reg.setConfig(StreamRegistryConfig{4U, true, true});
    reg.syncPhysicalDisplays({makePhysDisplay("disp:phys0", "Secret Hardware Monitor", true)});

    CreateStreamRequest adminReq;
    adminReq.viewer = makeViewer(50010);
    const auto adminOut =
        reg.createStream(1, "admin-1", "Owner PC", DeviceRole::Admin, adminReq, 2001, 10);
    EXPECT_EQ(adminOut.error, RegistryError::None);

    // Guest tries requesting Interactive -> clamped to GamepadOnly default!
    CreateStreamRequest guestReq;
    guestReq.viewer = makeViewer(50011);
    guestReq.requestedInputMode = InputControlMode::Interactive;
    const auto guestOut =
        reg.createStream(2, "guest-1", "Friend Phone", DeviceRole::Guest, guestReq, 2002, 20);
    EXPECT_EQ(guestOut.error, RegistryError::None);
    EXPECT_EQ(reg.findStream(2002)->inputPolicy.mode, InputControlMode::GamepadOnly);

    // Guest cannot escalate to Interactive, CAN self-downgrade to ViewOnly.
    EXPECT_EQ(reg.setInputPolicy(2, DeviceRole::Guest, 2002, InputControlMode::Interactive),
              RegistryError::Forbidden);
    EXPECT_EQ(reg.setInputPolicy(2, DeviceRole::Guest, 2002, InputControlMode::ViewOnly),
              RegistryError::None);

    // Admin promotes Guest to GamepadOnly, then triggers panic-mute -> flips Guest to ViewOnly
    // without touching Admin's Interactive policy!
    EXPECT_EQ(reg.setInputPolicy(1, DeviceRole::Admin, 2002, InputControlMode::GamepadOnly),
              RegistryError::None);
    EXPECT_EQ(reg.setPanicMuteGuests(DeviceRole::Guest, true), RegistryError::Forbidden);
    EXPECT_EQ(reg.setPanicMuteGuests(DeviceRole::Admin, true), RegistryError::None);
    EXPECT_EQ(reg.findStream(2001)->inputPolicy.mode, InputControlMode::Interactive);
    EXPECT_EQ(reg.findStream(2002)->inputPolicy.mode, InputControlMode::ViewOnly);

    // Unmute restores Guest's pre-panic GamepadOnly mode.
    EXPECT_EQ(reg.setPanicMuteGuests(DeviceRole::Admin, false), RegistryError::None);
    EXPECT_EQ(reg.findStream(2002)->inputPolicy.mode, InputControlMode::GamepadOnly);

    // Guest privacy isolation: sees only own stream and scrubbed display label.
    const auto guestSnap = reg.snapshotFor(2, DeviceRole::Guest);
    EXPECT_EQ(guestSnap.streams.size(), 1U);
    EXPECT_EQ(guestSnap.streams[0].streamId, 2002U);
    EXPECT_EQ(guestSnap.displays[0].friendlyName, std::string("Display 1"));

    // Admin sees full roster and real friendly name.
    const auto adminSnap = reg.adminSnapshot();
    EXPECT_EQ(adminSnap.streams.size(), 2U);
    EXPECT_EQ(adminSnap.displays[0].friendlyName, std::string("Secret Hardware Monitor"));
}

static void test_legacy_additive_and_gamestream_peer() {
    TEST("StreamRegistry: legacy POST /api/screen is non-evicting and preserves Sound-Alone + "
         "GameStream peer");
    ScreenEpoch epoch(1);
    StreamRegistry reg(epoch);
    reg.setHostScreen(makeHostScreen());
    reg.syncPhysicalDisplays({makePhysDisplay("disp:phys0", "Main", true)});

    ScreenPut putA;
    putA.video = PictureTarget::Self;
    putA.audio = SoundTarget::Picture;
    putA.viewer = makeViewer(50020);
    const auto outA =
        reg.upsertLegacyStream(1, "dev-a", "A", DeviceRole::Admin, putA, false, 3001, 1);
    EXPECT_EQ(outA.error, RegistryError::None);

    // Sibling B joins via legacy put -> does NOT evict A!
    ScreenPut putB;
    putB.video = PictureTarget::Self;
    putB.audio = SoundTarget::Self;
    putB.viewer = makeViewer(50021);
    const auto outB =
        reg.upsertLegacyStream(2, "dev-b", "B", DeviceRole::Guest, putB, false, 3002, 2);
    EXPECT_EQ(outB.error, RegistryError::None);
    EXPECT_EQ(reg.activeStreamCount(), 2U);

    // B stops video while keeping audio=self -> same streamId 3002 stays alive for Sound-Alone!
    ScreenPut stopVidB;
    stopVidB.video = PictureTarget::None;
    const auto soundAloneB =
        reg.upsertLegacyStream(2, "dev-b", "B", DeviceRole::Guest, stopVidB, false, 3099, 3);
    EXPECT_EQ(soundAloneB.error, RegistryError::None);
    EXPECT_EQ(soundAloneB.streamId, 3002U);
    EXPECT(!reg.findStream(3002)->hasVideo);
    EXPECT(reg.findStream(3002)->hasAudio);

    // GameStream external peer coexists cleanly and keeps shouldMuteHostSpeakers refcounted.
    VideoParams gsVideo{VideoCodec::Hevc, 1920, 1080, 60};
    const auto gs =
        reg.registerExternalPeer(2U, "moonlight-1", "Moonlight", "disp:phys0", gsVideo, true, 4);
    EXPECT_EQ(gs.error, RegistryError::None);
    EXPECT_EQ(reg.activeStreamCount(), 3U);
    EXPECT(reg.shouldMuteHostSpeakers());

    // Any viewer choosing Both disables host speaker muting.
    PatchStreamRequest patchBoth;
    patchBoth.audioRoute = AudioRouteMode::Both;
    EXPECT_EQ(reg.patchStream(1, DeviceRole::Admin, 3001, patchBoth).error, RegistryError::None);
    EXPECT(!reg.shouldMuteHostSpeakers());

    EXPECT_EQ(reg.unregisterExternalPeer(2U, EndReason::Stopped).error, RegistryError::None);
    EXPECT_EQ(reg.activeStreamCount(), 2U);
}

static void test_encode_budget_five_step_ladder() {
    TEST("EncodeBudgetManager: 5-step degradation ladder, 20% bucket quantizer, dynamic split");
    EXPECT_EQ(quantizeBitrateBucketMbps(19'800'000ULL), 19U);
    EXPECT_EQ(quantizeBitrateBucketMbps(50'000'000ULL), 48U);
    EXPECT_EQ(quantizeBitrateBucketMbps(250'000'000ULL), 250U);

    ViewerDescriptor viewer = makeViewer(50030, true);
    EncodeProfileKey key1{111U, VideoCodec::Hevc,          3840, 2160, 120,
                          true, ChromaSubsampling::Yuv420, 80};
    EncodeProfileKey key2{111U,  VideoCodec::H264,          1920, 1080, 60,
                          false, ChromaSubsampling::Yuv420, 20};

    // Level 1: Primary HW available.
    std::vector<EncodeAdapterCapacity> adapters = {
        {0U, true, true, 4U, 0U, 0.25},
        {1U, false, true, 4U, 0U, 0.10},
    };
    const auto d1 = EncodeBudgetManager::decideAllocation(key1, viewer, {}, adapters, false);
    EXPECT_EQ(d1.level, EncodeAllocationLevel::Level1PrimaryHw);
    EXPECT(!d1.reuseExistingPipeline);
    EXPECT_EQ(d1.chosenAdapterIndex, 0U);

    // Level 0: Exact profile match reuses pipeline 10 with 0 new HW sessions.
    std::vector<ActivePipelineSummary> pipes = {{10U, key1, 0U, false, 1U}};
    const auto d0 = EncodeBudgetManager::decideAllocation(key1, viewer, pipes, adapters, false);
    EXPECT_EQ(d0.level, EncodeAllocationLevel::Level0ExactReuse);
    EXPECT(d0.reuseExistingPipeline);
    EXPECT_EQ(d0.existingPipelineId, 10U);

    // Level 2: Primary saturated / failed -> offload to secondary GPU.
    const auto d2 = EncodeBudgetManager::decideAllocation(key2, viewer, pipes, adapters, true);
    EXPECT_EQ(d2.level, EncodeAllocationLevel::Level2SecondaryGpuOffload);
    EXPECT_EQ(d2.chosenAdapterIndex, 1U);

    // Level 3: All GPUs full -> snap to compatible active profile on same display.
    std::vector<EncodeAdapterCapacity> fullAdapters = {
        {0U, true, true, 4U, 4U, 0.95},
        {1U, false, true, 4U, 4U, 0.95},
    };
    const auto d3 = EncodeBudgetManager::decideAllocation(key2, viewer, pipes, fullAdapters, true);
    EXPECT_EQ(d3.level, EncodeAllocationLevel::Level3ClosestActiveSnap);
    EXPECT(d3.reuseExistingPipeline);
    EXPECT_EQ(d3.existingPipelineId, 10U);

    // Level 4: Incompatible display + GPUs full -> bounded SW 720p30 6Mbps (max 2 sessions).
    EncodeProfileKey keyOtherDisp = key2;
    keyOtherDisp.displaySourceKey = 999U;
    const auto d4 =
        EncodeBudgetManager::decideAllocation(keyOtherDisp, viewer, pipes, fullAdapters, true);
    EXPECT_EQ(d4.level, EncodeAllocationLevel::Level4BoundedSoftware);
    EXPECT(d4.softwareEncoder);
    EXPECT_EQ(d4.effectiveKey.width, SW_FALLBACK_MAX_WIDTH);
    EXPECT_EQ(d4.effectiveKey.height, SW_FALLBACK_MAX_HEIGHT);
    EXPECT_EQ(d4.effectiveKey.fps, SW_FALLBACK_MAX_FPS);
    EXPECT(d4.effectiveKey.bitrateBucketMbps <= 6U);

    // Exhausted: 2 SW sessions already active -> 503 Exhausted without touching live pipelines.
    pipes.push_back({11U, keyOtherDisp, 0U, true, 1U});
    pipes.push_back({12U, keyOtherDisp, 0U, true, 1U});
    EncodeProfileKey keyThirdDisp = key2;
    keyThirdDisp.displaySourceKey = 777U;
    const auto d5 =
        EncodeBudgetManager::decideAllocation(keyThirdDisp, viewer, pipes, fullAdapters, true);
    EXPECT_EQ(d5.level, EncodeAllocationLevel::Exhausted);

    // Shared-bitstream dynamic split trigger.
    SharedSplitMetrics m;
    m.leaderTargetBps = 40'000'000ULL;
    m.subscriberTargetBps = 20'000'000ULL; // 0.5x < 0.65x
    m.belowRatioSinceUs = 1'000'000ULL;
    m.nowUs = 3'000'000ULL; // only 2 s -> do not split yet
    EXPECT(!EncodeBudgetManager::shouldSplitSharedSubscriber(m));
    m.nowUs = 4'500'000ULL; // 3.5 s >= 3 s -> split!
    EXPECT(EncodeBudgetManager::shouldSplitSharedSubscriber(m));

    SharedSplitMetrics pli;
    pli.subscriberPliCount10s = 4U;
    pli.siblingHasZeroLoss = true;
    EXPECT(EncodeBudgetManager::shouldSplitSharedSubscriber(pli));
}

int main() {
    return satellite::test::runMain("test_stream_registry", []() {
        test_sixteen_streams_and_cast_cap();
        test_virtual_lease_refcount_and_limit();
        test_guest_governance_isolation_and_panic_mute();
        test_legacy_additive_and_gamestream_peer();
        test_encode_budget_five_step_ladder();
    });
}
