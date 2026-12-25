// SPDX-License-Identifier: LGPL-3.0-or-later
// Cast media video cap (<= 1920x1080 @ 60 fps H.264), parity-disabled SendController,
// TWCC/RR/PLI/FIR feedback into FrameSchedule, 1 Hz still-frame keepalive, and
// slow-receiver STREAM_STATS pacing.
#include "core/cast/cast_feedback.h"
#include "core/screen/frame_schedule.h"
#include "test_util.h"

#include <cstdint>

using namespace satellite::cast;
using namespace satellite::screen;

namespace {

SendLimits castLimits() {
    SendLimits limits;
    limits.bitrate.startBps = 12'000'000;
    limits.bitrate.floorBps = 2'000'000;
    limits.bitrate.capBps = 25'000'000;
    limits.bitrate.frameIntervalUs = 16'667; // 60 fps
    limits.maxFrameBytes = 256'000;
    limits.parityEnabled = false;
    return limits;
}

void testPickCastVideoCapsAndCodec() {
    TEST("pick_cast_video_caps_1080p60_h264");
    HostScreen host;
    host.width = 3840;
    host.height = 2160;
    host.refreshHz = 120;
    host.encoderCount = 2;
    host.encoders[0] = {VideoCodec::Hevc, 3840, 2160};
    host.encoders[1] = {VideoCodec::H264, 3840, 2160};

    // 4K TV is capped to 1920x1080 @ 60 fps H.264.
    const auto p4k = pickCastVideo(ReceiverStatus::Size{3840, 2160}, host);
    EXPECT(p4k.has_value());
    if (p4k) {
        EXPECT(p4k->codec == VideoCodec::H264);
        EXPECT_EQ(p4k->width, uint32_t{1920});
        EXPECT_EQ(p4k->height, uint32_t{1080});
        EXPECT_EQ(p4k->fps, uint32_t{60});
    }

    // 720p TV gets 1280x720 @ 60 fps.
    const auto p720 = pickCastVideo(ReceiverStatus::Size{1280, 720}, host);
    EXPECT(p720.has_value());
    if (p720) {
        EXPECT_EQ(p720->width, uint32_t{1280});
        EXPECT_EQ(p720->height, uint32_t{720});
        EXPECT_EQ(p720->fps, uint32_t{60});
    }

    // Unknown TV display defaults to 1920x1080 cap.
    const auto pUnknown = pickCastVideo(std::nullopt, host);
    EXPECT(pUnknown.has_value());
    if (pUnknown) {
        EXPECT_EQ(pUnknown->width, uint32_t{1920});
        EXPECT_EQ(pUnknown->height, uint32_t{1080});
    }

    // Host without H.264 cannot stream to Cast.
    HostScreen hevcOnly = host;
    hevcOnly.encoderCount = 1;
    EXPECT(!pickCastVideo(ReceiverStatus::Size{1920, 1080}, hevcOnly).has_value());
}

void testParityDisabledOnCastController() {
    TEST("parity_disabled_on_cast_controller");
    SendController ctrl(castLimits(), 0);
    const ShardPlan plan = planFrame(30'000, 1100);
    EXPECT(plan.valid());
    EXPECT_EQ(ctrl.parityShards(plan, 1'000'000), uint32_t{0});

    // Even after loss reports, Cast produces 0 parity shards and no parity repair orders.
    ReportMessage rep;
    rep.highestPacket = 200;
    rep.receivedPackets = 180;
    rep.maxLossRun = 4;
    rep.gap = true;
    rep.gapFrame = 1;
    const auto repair = ctrl.onReport(rep, 1, 1'000'000);
    EXPECT(!repair.has_value());
    EXPECT_EQ(ctrl.parityShards(plan, 1'050'000), uint32_t{0});
}

void testTwccRttPliFirAndKeepalive() {
    TEST("twcc_rtt_pli_fir_and_keepalive");
    constexpr uint32_t SSRC = 0x10203040U;
    ReportWatch watch;
    watch.start(0, 10'000);
    FrameSchedule schedule(castLimits(), 0, watch);
    CastFeedbackAdapter fb(SSRC, 16'667);

    // Send frame 1 (keyframe, 6 packets, twcc 1..6).
    const auto due1 = fb.nextDue(schedule, 1200, false, 0);
    EXPECT(due1.order.kind == FrameKind::Keyframe);
    for (uint16_t s = 1; s <= 6; ++s) { fb.onPacketSent(s, 1, true, 1180, 0); }
    SentFlight fl1;
    fl1.frame = 1;
    fl1.refFrame = 0;
    fl1.plan = planFrame(6'600, 1100);
    fl1.firstSendUs = 0;
    fl1.lastPacketNumber = 6;
    schedule.onFrameSent(fl1, true, 0, 0);
    fb.onFrameFinished(1, 6, 6, true, 0);
    EXPECT(fb.awaitingFeedback());

    // ReportWatch stops ordering if no feedback arrives while sent packets are unacknowledged.
    const auto stalled = fb.nextDue(schedule, 1200, false, 500'000);
    EXPECT(stalled.order.kind == FrameKind::Skip);

    // Deliver compound RR (20 ms RTT) + TWCC acknowledging all 6 packets.
    const uint64_t srNtp = unixUsToNtp(1'000'000);
    const uint64_t nowNtp = unixUsToNtp(1'025'000);
    const auto dlsr = static_cast<uint32_t>((5'000ULL << 16U) / 1'000'000ULL);
    RtcpInbound rtcp;
    rtcp.reportCount = 1;
    rtcp.reports[0] = {SSRC, 0, 0, 6, 0, ntpCompact(srNtp), dlsr};
    rtcp.twcc.present = true;
    rtcp.twcc.baseSeq = 1;
    rtcp.twcc.packetStatusCount = 6;
    rtcp.twcc.count = 6;
    for (size_t i = 0; i < 6; ++i) {
        rtcp.twcc.packets[i] = {static_cast<uint16_t>(1 + i), true,
                                static_cast<int64_t>(20'000 + i * 250)};
    }
    fb.onRtcp(rtcp, 25'000, nowNtp, schedule);
    EXPECT(!fb.awaitingFeedback());
    EXPECT(schedule.controller().roundTripUs().has_value());
    if (const auto rtt = schedule.controller().roundTripUs()) {
        EXPECT(*rtt >= 19'000U && *rtt <= 21'000U);
    }
    EXPECT_EQ(schedule.controller().ackFrame(), uint32_t{1});

    // Still screen: before 900 ms we order Predicted (waiting for change) with askAgainUs at 900
    // ms.
    const auto stillBefore = fb.nextDue(schedule, 1200, false, 500'000);
    EXPECT(stillBefore.order.kind == FrameKind::Predicted);
    EXPECT(stillBefore.askAgainUs.has_value());
    if (stillBefore.askAgainUs) { EXPECT(*stillBefore.askAgainUs <= CAST_KEEPALIVE_US); }

    // At 900 ms, 1 Hz keepalive upgrades Predicted to Again even though no TWCC came while still.
    const auto keepalive = fb.nextDue(schedule, 1200, false, CAST_KEEPALIVE_US);
    EXPECT(keepalive.order.kind == FrameKind::Again);

    // PLI requests a keyframe; sticky across subsequent non-PLI TWCC until keyframe is sent.
    RtcpInbound pli;
    pli.pli = true;
    pli.pliMediaSsrc = SSRC;
    fb.onRtcp(pli, 950'000, unixUsToNtp(1'950'000), schedule);
    RtcpInbound plainTwcc;
    plainTwcc.twcc.present = true;
    plainTwcc.twcc.baseSeq = 6;
    plainTwcc.twcc.count = 1;
    plainTwcc.twcc.packets[0] = {6, true, 960'000};
    fb.onRtcp(plainTwcc, 960'000, unixUsToNtp(1'960'000), schedule);
    const auto kfDue = fb.nextDue(schedule, 1200, false, 960'000);
    EXPECT(kfDue.order.kind == FrameKind::Keyframe);

    // Send that keyframe (frame 2) and check FIR deduplication on repeated seqNr.
    fb.onPacketSent(7, 2, true, 1180, 960'000);
    SentFlight fl2;
    fl2.frame = 2;
    fl2.refFrame = 0;
    fl2.plan = planFrame(1100, 1100);
    fl2.firstSendUs = 960'000;
    fl2.lastPacketNumber = 7;
    schedule.onFrameSent(fl2, true, 960'000, 960'000);
    fb.onFrameFinished(2, 1, 7, true, 960'000);

    RtcpInbound fir;
    fir.fir = true;
    fir.firMediaSsrc = SSRC;
    fir.firSeqNr = 1;
    fb.onRtcp(fir, 1'300'000, unixUsToNtp(2'300'000), schedule);
    EXPECT(fb.nextDue(schedule, 1200, false, 1'300'000).order.kind == FrameKind::Keyframe);
    fb.onFrameFinished(3, 1, 8, true, 1'300'000);
    SentFlight fl3 = fl2;
    fl3.frame = 3;
    fl3.firstSendUs = 1'300'000;
    schedule.onFrameSent(fl3, true, 1'300'000, 1'300'000);

    // Repeated FIR with the same seqNr=1 must NOT force another keyframe.
    fb.onRtcp(fir, 1'600'000, unixUsToNtp(2'600'000), schedule);
    EXPECT(fb.nextDue(schedule, 1200, false, 1'600'000).order.kind != FrameKind::Keyframe);
}

void testSlowReceiverMetricsDriveViewerPace() {
    TEST("slow_receiver_metrics_drive_viewer_pace");
    constexpr uint32_t SSRC = 0x55555555U;
    ReportWatch watch;
    watch.start(1'000'000, 5'000);
    FrameSchedule schedule(castLimits(), 0, watch);
    CastFeedbackAdapter fb(SSRC, 16'667);

    EXPECT_EQ(schedule.pace().intervalUs(), uint32_t{16'667});
    EXPECT(!schedule.pace().slowed());

    // Receiver reports 35 ms decode time and 80 ms jitter buffer on a 60 fps stream.
    ReceiverPaceReading slow;
    slow.decodeUs = 35'000;
    slow.bufferUs = 80'000;
    slow.fpsMilli = 28'000;
    slow.framesDropped = 5;
    slow.generation = 1;
    fb.onReceiverMetrics(slow, 60, 1'000'000, schedule);

    // During the bounded 80 ms drain, orders pause and askAgainUs points at drain end.
    const auto duringDrain = fb.nextDue(schedule, 1200, false, 1'020'000);
    EXPECT(duringDrain.order.kind == FrameKind::Skip);
    EXPECT(duringDrain.askAgainUs.has_value());
    if (duringDrain.askAgainUs) { EXPECT(*duringDrain.askAgainUs <= 1'080'000ULL); }

    // After 80 ms drain ends, ViewerPace resumes at the slower interval (~38.5 ms, ~26 fps)
    // rather than freezing for 5 s.
    const auto afterDrain = fb.nextDue(schedule, 1200, false, 1'085'000);
    EXPECT(afterDrain.order.kind != FrameKind::Skip);
    EXPECT(schedule.pace().slowed());
    EXPECT(schedule.pace().intervalUs() >= 35'000U);
}

void testRtcp32BitWrapAndMixedClockDomainPathWait() {
    TEST("rr_and_twcc_32bit_wrap_does_not_stall_path_wait");
    constexpr uint32_t SSRC = 0x22334455U;
    // Peer TWCC monotonic clock starts 5 hours ahead of host stream clock.
    constexpr int64_t PEER_OFFSET_US = 18'000'000'000LL;
    constexpr uint32_t RTT_US = 20'000U;
    constexpr uint32_t OWD_US = 10'000U;
    ReportWatch watch;
    watch.start(0, RTT_US);
    FrameSchedule schedule(castLimits(), 0, watch);
    CastFeedbackAdapter fb(SSRC, 16'667);

    uint16_t seq = 1;
    uint32_t frame = 1;
    const auto sendAndAck = [&](uint64_t sendUs, bool withRr, bool withTwcc,
                                uint32_t extraQueueUs) {
        const uint16_t first = seq;
        for (uint16_t i = 0; i < 6; ++i) { fb.onPacketSent(seq++, frame, true, 1180, sendUs); }
        SentFlight fl;
        fl.frame = frame;
        fl.refFrame = frame == 1 ? 0 : frame - 1;
        fl.plan = planFrame(6'600, 1100);
        fl.firstSendUs = sendUs;
        fl.lastPacketNumber = static_cast<uint16_t>(seq - 1U);
        schedule.onFrameSent(fl, true, sendUs, sendUs);
        fb.onFrameFinished(frame, 6, static_cast<uint16_t>(seq - 1U), frame == 1, sendUs);
        frame++;

        const uint64_t rttNow = RTT_US + extraQueueUs;
        const uint64_t nowUs = sendUs + rttNow + 5'000ULL;
        const uint64_t srNtp = unixUsToNtp(10'000'000ULL + sendUs);
        const uint64_t nowNtp = unixUsToNtp(10'000'000ULL + nowUs);
        const auto dlsr = static_cast<uint32_t>((5'000ULL << 16U) / 1'000'000ULL);
        RtcpInbound rtcp;
        if (withRr) {
            rtcp.reportCount = 1;
            rtcp.reports[0] = {SSRC, 0, 0, seq, 0, ntpCompact(srNtp), dlsr};
        }
        if (withTwcc) {
            rtcp.twcc.present = true;
            rtcp.twcc.baseSeq = first;
            rtcp.twcc.packetStatusCount = 6;
            rtcp.twcc.count = 6;
            for (size_t i = 0; i < 6; ++i) {
                rtcp.twcc.packets[i] = {static_cast<uint16_t>(first + i), true,
                                        PEER_OFFSET_US + static_cast<int64_t>(sendUs) + OWD_US +
                                            static_cast<int64_t>(extraQueueUs) +
                                            static_cast<int64_t>(i * 100)};
            }
        }
        fb.onRtcp(rtcp, nowUs, nowNtp, schedule);
    };

    // Walk across 35.8 min (2^31 us) and 71.6 min (2^32 us) with mixed compound,
    // TWCC-only, and RR-only reports; uncongested path must never spike lateUs or stall.
    const std::array<uint64_t, 8> timestampsUs = {
        100'000ULL,
        1'000'000ULL,
        (1ULL << 31U) - 500'000ULL,
        (1ULL << 31U) + 100'000ULL,
        (1ULL << 31U) + 1'000'000ULL,
        (1ULL << 32U) - 500'000ULL,
        (1ULL << 32U) + 100'000ULL,
        (1ULL << 32U) + 1'000'000ULL,
    };
    for (size_t i = 0; i < timestampsUs.size(); ++i) {
        const bool withRr = (i % 3U) != 1U;
        const bool withTwcc = (i % 3U) != 2U;
        sendAndAck(timestampsUs[i], withRr, withTwcc, 0);
        EXPECT(!schedule.pathWait().full());
        EXPECT_TELLING(schedule.pathWait().lateUs() <= 2'000U,
                       "false lateUs=" << schedule.pathWait().lateUs() << " at step " << i);
    }
    EXPECT(schedule.controller().roundTripUs().has_value());
    if (const auto rtt = schedule.controller().roundTripUs()) {
        EXPECT(*rtt >= 19'000U && *rtt <= 21'000U);
    }

    TEST("twcc_only_queuing_delay_drives_path_wait_without_polluting_rtt");
    ReportWatch twccWatch;
    twccWatch.start(0, RTT_US);
    FrameSchedule twccSched(castLimits(), 0, twccWatch);
    CastFeedbackAdapter twccFb(SSRC, 16'667);

    // Send 3 flights of 20 packets with TWCC-only (no RR blocks).
    uint16_t tseq = 1;
    for (uint32_t f = 1; f <= 3; ++f) {
        const uint64_t sendUs = uint64_t{f} * 20'000ULL;
        const uint16_t startSeq = tseq;
        for (uint16_t i = 0; i < 20; ++i) { twccFb.onPacketSent(tseq++, f, true, 1180, sendUs); }
        SentFlight fl;
        fl.frame = f;
        fl.refFrame = f == 1 ? 0 : f - 1;
        fl.plan = planFrame(22'000, 1100);
        fl.firstSendUs = sendUs;
        fl.lastPacketNumber = static_cast<uint16_t>(tseq - 1U);
        twccSched.onFrameSent(fl, true, sendUs, sendUs);
        twccFb.onFrameFinished(f, 20, static_cast<uint16_t>(tseq - 1U), f == 1, sendUs);

        // Flight 1 baseline (0 ms queue), flight 2 +25 ms queue, flight 3 +50 ms queue
        // while leaving flight 3 only half acknowledged so !allArrived and Rule A triggers.
        RtcpInbound rtcp;
        rtcp.twcc.present = true;
        rtcp.twcc.baseSeq = startSeq;
        const size_t ackCount = f < 3 ? 20U : 10U;
        rtcp.twcc.packetStatusCount = static_cast<uint16_t>(ackCount);
        rtcp.twcc.count = ackCount;
        const int64_t queueUs = f == 1 ? 0 : (f == 2 ? 25'000 : 50'000);
        const int64_t perPktUs = f == 1 ? 50 : 1'050; // flight 2 span ~20 ms (> 0.9 * 16.7 ms)
        for (size_t i = 0; i < ackCount; ++i) {
            rtcp.twcc.packets[i] = {static_cast<uint16_t>(startSeq + i), true,
                                    PEER_OFFSET_US + static_cast<int64_t>(sendUs) + queueUs +
                                        static_cast<int64_t>(i) * perPktUs};
        }
        twccFb.onRtcp(rtcp, sendUs + static_cast<uint64_t>(queueUs) + 25'000ULL,
                      unixUsToNtp(10'000'000ULL + sendUs), twccSched);
    }
    EXPECT(twccSched.pathWait().lateUs() >= 40'000U);
    EXPECT(twccSched.pathWait().full());
    EXPECT(!twccSched.controller().roundTripUs().has_value());

    // Now deliver an RR-only report after TWCC established the baseline -> no jump!
    const uint64_t rrSendUs = 120'000ULL;
    const uint64_t rrNowUs = rrSendUs + RTT_US + 5'000ULL;
    RtcpInbound rrOnly;
    rrOnly.reportCount = 1;
    rrOnly.reports[0] = {SSRC,
                         0,
                         0,
                         tseq,
                         0,
                         ntpCompact(unixUsToNtp(10'000'000ULL + rrSendUs)),
                         static_cast<uint32_t>((5'000ULL << 16U) / 1'000'000ULL)};
    twccFb.onRtcp(rrOnly, rrNowUs, unixUsToNtp(10'000'000ULL + rrNowUs), twccSched);
    EXPECT(twccSched.controller().roundTripUs().has_value());
    EXPECT_EQ(twccSched.pathWait().lateUs(), uint64_t{0});
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_feedback", [] {
        testPickCastVideoCapsAndCodec();
        testParityDisabledOnCastController();
        testTwccRttPliFirAndKeepalive();
        testSlowReceiverMetricsDriveViewerPace();
        testRtcp32BitWrapAndMixedClockDomainPathWait();
    });
}
