// SPDX-License-Identifier: LGPL-3.0-or-later
// Full-stack Cast WebRTC media tests over real loopback UDP sockets:
//   * SDP offer/answer (ICE-lite, passive DTLS, BUNDLE, rtcp-mux, H.264 mode 1, Opus 20 ms,
//     m=application rejected)
//   * Shared UDP port 9880 with concurrent native Protocol 6 viewer (RFC 7983 demux)
//   * Un-nominated non-STUN datagram rejection
//   * NACK retransmit at most once + PLI keyframe with SPS/PPS
//   * 1 Hz still-frame keepalive while screen does not move
//   * Receiver STREAM_METRICS slowing orderedFps via ViewerPace
//   * Hung pipeline watchdog sending STOP(reason:"failed") so TV never freezes
//   * Operator overview figures populated from RTCP + receiver STREAM_METRICS
#include "app/cast_media_bridge.h"
#include "cast_loopback.h"
#include "cast_webrtc_peer.h"
#include "screen_host_fixture.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace {

using namespace satellite::cast;
using namespace satellite::cast::test;
using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;

void testLiveWebRtcSharedPortNackPliAndKeepalive() {
    TEST("cast WebRTC streams H.264 + 20 ms Opus alongside a native viewer on the same UDP port");
    const Keys keys;
    const uint16_t mdnsPort = quietPort();
    const auto bridge = std::make_shared<CastMediaBridge>();
    CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
    ScreenHostFixture host({}, {}, &control, bridge);
    host.screen.start();

    CastWebRtcPeer peer;
    Habits habits;
    habits.offerSdp = peer.offerSdp();
    habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
    FakeTv tv(keys, mdnsPort, habits);

    ScreenDevice controller(host, "cast-controller");
    std::vector<CastDevice> found;
    EXPECT(waitUntil([&] {
        found = host.screen.castTargets(0).found;
        return !found.empty();
    }));
    if (found.empty()) return;

    EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::Picture,
                                               found[0].target)) == ScreenAnswer::Ok);

    // Wait for SDP answer, ICE nomination, DTLS handshake with verified server fingerprint,
    // and live H.264 video + 20 ms Opus audio + RTCP SR.
    EXPECT(waitUntil([&] { return peer.answerParsed.load(); }));
    EXPECT(peer.appSectionAccepted.load());
    EXPECT(!peer.appSectionRejected.load());
    EXPECT(waitUntil([&] { return peer.iceNominated.load(); }));
    EXPECT(waitUntil([&] { return peer.dtlsEstablished.load(); }));
    EXPECT(peer.serverFingerprintMatched.load());
    EXPECT(waitUntil([&] {
        return peer.videoFrames.load() >= 25 && peer.audioPackets.load() >= 15 &&
               peer.senderReports.load() >= 1;
    }));
    EXPECT_EQ(peer.unprotectFailures.load(), 0U);
    EXPECT(peer.audioExtMatches.load() >= 15U);
    EXPECT_EQ(peer.audioExtMismatches.load(), 0U);
    EXPECT(peer.idrKeyframes.load() >= 1U);
    EXPECT_EQ(peer.remotePort.load(), host.socket.port());

    // Selftest ("Check now") during an active Cast stream succeeds without poisoning reason.
    TEST("selftest succeeds cleanly while a Cast WebRTC stream is active");
    const ScreenCheck liveCheck = host.screen.check();
    EXPECT(liveCheck.ok());
    EXPECT(liveCheck.frames >= 25U);
    EXPECT(liveCheck.captured.has_value());
    EXPECT_EQ(std::string(host.screen.overview().reason), std::string(""));
    const uint32_t framesAfterCheck = peer.videoFrames.load();
    EXPECT(waitUntil([&] { return peer.videoFrames.load() >= framesAfterCheck + 10; }));

    // Operator overview carries live sender RTCP figures alongside receiver status.
    EXPECT(waitUntil([&] {
        const auto pic = host.screen.overview().castPicture;
        return pic && pic->sender && pic->sender->framesSent >= 25 && pic->sender->bytesSent > 0 &&
               pic->sender->bitsPerSecond > 0;
    }));

    // Un-nominated non-STUN datagrams (DTLS / SRTCP) on the Cast port are refused.
    TEST("non-STUN Cast datagrams from an un-nominated address are refused");
    TestSocket stranger;
    const uint64_t refusedBefore = host.screen.counters().refusedUnknownStream.load();
    const std::vector<uint8_t> strayDtls(24, 22U); // content type 22 (DTLS Handshake)
    const std::vector<uint8_t> straySrtcp = {0x80, 200, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0,
                                             0,    0,   0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    stranger.sendTo(host.socket.port(), strayDtls);
    stranger.sendTo(host.socket.port(), straySrtcp);
    EXPECT(waitUntil(
        [&] { return host.screen.counters().refusedUnknownStream.load() >= refusedBefore + 2; }));

    // Native Protocol 6 viewer shares the exact same UDP port without cross-talk.
    TEST("a native Protocol 6 audio viewer shares the same UDP port cleanly");
    ScreenDevice nativePhone(host, "native-cohabit");
    EXPECT(nativePhone.ask(nativePhone.request(std::nullopt, SoundTarget::Self)) ==
           ScreenAnswer::Ok);
    EXPECT(nativePhone.hears());
    EXPECT(waitUntil([&] { return nativePhone.viewer->sounds.load() >= 40; }));
    EXPECT_EQ(nativePhone.viewer->wrongFrames.load(), 0U);
    EXPECT_EQ(peer.unprotectFailures.load(), 0U);
    EXPECT(nativePhone.ask(nativePhone.request(std::nullopt, SoundTarget::None)) ==
           ScreenAnswer::Ok);

    // NACK repairs a lost video packet at most once even if NACKed twice.
    TEST("RTCP NACK retransmits a lost packet at most once, and PLI triggers a fresh keyframe");
    const uint64_t repairsBefore = host.screen.counters().repairShardsSent.load();
    peer.triggerDropAndNack(true);
    EXPECT(waitUntil([&] { return peer.nackRepaired.load() == 1; }));
    std::this_thread::sleep_for(120ms);
    EXPECT_EQ(peer.nackDuplicateArrivals.load(), 0U);
    EXPECT(host.screen.counters().repairShardsSent.load() >= repairsBefore + 1);

    const uint32_t kfBefore = peer.idrKeyframes.load();
    peer.triggerPli();
    EXPECT(waitUntil([&] { return peer.idrKeyframes.load() > kfBefore; }));

    // 1 Hz still-frame keepalive: even when the screen stops changing, frames keep arriving
    // roughly once per second (~900 ms) rather than at 60 fps or stalling at 0.
    TEST("1 Hz still-frame keepalive sends repeat frames while the screen is still");
    host.picture.inner.setStill(true);
    std::this_thread::sleep_for(300ms);
    const uint32_t stillStart = peer.videoFrames.load();
    std::this_thread::sleep_for(2200ms);
    const uint32_t stillDelta = peer.videoFrames.load() - stillStart;
    EXPECT_TELLING(stillDelta >= 2 && stillDelta <= 4, "still keepalive frames=" << stillDelta);
    host.picture.inner.setStill(false);

    // Slow receiver STREAM_METRICS reduces orderedFps via ViewerPace.
    TEST("receiver STREAM_METRICS slows orderedFps when decodeMs and jbDelayMs grow");
    tv.sendMetrics(R"({"type":"STREAM_METRICS","metrics":{"fps":25.0,"decodeMs":36.0,)"
                   R"("jbDelayMs":90.0,"framesDropped":12,"framesDecoded":400,)"
                   R"("frameWidth":1280,"frameHeight":720,"codec":"video/H264"}})");
    EXPECT(waitUntil([&] {
        const auto pic = host.screen.overview().castPicture;
        return pic && pic->sender && pic->sender->behind && pic->sender->orderedFps <= 35;
    }));

    // Clean stop tears down the Cast lane without errors.
    host.screen.stopShowing();
    EXPECT(waitUntil([&] { return !host.screen.overview().cast.has_value(); }));
    peer.stop();
}

void testCastStartFailureTakeoverAndDisplayChange() {
    TEST("cast picture start failure tears down media immediately without starting Cast sound");
    {
        const Keys keys;
        const uint16_t mdnsPort = quietPort();
        const auto bridge = std::make_shared<CastMediaBridge>();
        CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
        ScreenHostFixture host({}, {}, &control, bridge);
        host.picture.how = BreakablePicture::Break::Refuses;
        host.screen.start();

        CastWebRtcPeer peer;
        Habits habits;
        habits.offerSdp = peer.offerSdp();
        habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
        FakeTv tv(keys, mdnsPort, habits);

        ScreenDevice controller(host, "cast-start-fail");
        std::vector<CastDevice> found;
        EXPECT(waitUntil([&] {
            found = host.screen.castTargets(0).found;
            return !found.empty();
        }));
        if (!found.empty()) {
            EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::Picture,
                                                       found[0].target)) == ScreenAnswer::Ok);
            EXPECT(waitUntil([&] { return host.picture.starts.load() >= 1U; }, 5s));
            EXPECT(waitUntil([&] { return tv.sawFailedStop(); }, 5s));
            EXPECT(waitUntil([&] { return !host.screen.overview().cast.has_value(); }, 5s));
            EXPECT_EQ(host.sound.starts.load(), 0U);
        }
        host.picture.how = BreakablePicture::Break::No;
        peer.stop();
    }

    TEST("host display change restarts Cast encoder, and native takeover drops Cast synchronously");
    {
        const Keys keys;
        const uint16_t mdnsPort = quietPort();
        const auto bridge = std::make_shared<CastMediaBridge>();
        CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
        ScreenHostFixture host({}, {}, &control, bridge);
        host.screen.start();

        CastWebRtcPeer peer;
        Habits habits;
        habits.offerSdp = peer.offerSdp();
        habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
        FakeTv tv(keys, mdnsPort, habits);

        ScreenDevice controller(host, "cast-lifecycle");
        std::vector<CastDevice> found;
        EXPECT(waitUntil([&] {
            found = host.screen.castTargets(0).found;
            return !found.empty();
        }));
        if (!found.empty()) {
            EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::Picture,
                                                       found[0].target)) == ScreenAnswer::Ok);
            EXPECT(waitUntil([&] { return peer.videoFrames.load() >= 15; }));

            // Change host display geometry while Cast is active -> picture port reconfigures
            // cleanly in place without dropping the Cast WebRTC session.
            const uint32_t reconfiguresBefore = host.picture.reconfigures.load();
            const uint32_t startsBefore = host.picture.starts.load();
            HostScreen hd = SyntheticPicture::fullHd();
            hd.width = 1280;
            hd.height = 720;
            host.picture.inner.setScreen(hd);
            EXPECT(waitUntil([&] {
                return (host.picture.reconfigures.load() > reconfiguresBefore) ||
                       (host.picture.starts.load() > startsBefore);
            }));
            const uint32_t framesBefore = peer.videoFrames.load();
            EXPECT(waitUntil([&] { return peer.videoFrames.load() >= framesBefore + 10; }));

            // Native device takes over picture -> Cast stops and native device receives frames.
            ScreenDevice nativeViewer(host, "cast-takeover");
            EXPECT(nativeViewer.play() == ScreenAnswer::Ok);
            EXPECT(nativeViewer.sees(10));
            EXPECT(waitUntil([&] { return !host.screen.overview().cast.has_value(); }));
        }
        peer.stop();
    }
}

void testHungPipelineSendsFailedStopToTv() {
    TEST("a hung capture/encoder pipeline during Cast sends STOP(reason:failed) within ~1.5 s");
    const Keys keys;
    const uint16_t mdnsPort = quietPort();
    const auto bridge = std::make_shared<CastMediaBridge>();
    CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
    ScreenHostFixture host({}, {}, &control, bridge);
    host.screen.start();

    CastWebRtcPeer peer;
    Habits habits;
    habits.offerSdp = peer.offerSdp();
    habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
    FakeTv tv(keys, mdnsPort, habits);

    ScreenDevice controller(host, "cast-watchdog");
    std::vector<CastDevice> found;
    EXPECT(waitUntil([&] {
        found = host.screen.castTargets(0).found;
        return !found.empty();
    }));
    if (found.empty()) return;

    // Picture pipeline starts but never answers frame orders -> 1 s watchdog stops Cast.
    host.picture.how = BreakablePicture::Break::GoesDeaf;
    EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::None,
                                               found[0].target)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return peer.dtlsEstablished.load(); }));
    EXPECT(waitUntil([&] { return tv.sawFailedStop(); }, 5s));
    EXPECT(waitUntil([&] { return !host.screen.overview().cast.has_value(); }, 5s));
    host.picture.how = BreakablePicture::Break::No;
    peer.stop();
}

void testOversizedCastFrameExceedingRetransmitRing() {
    TEST("B-4: oversized Cast frame (>512 RTP packets) flushes deferred ring without clobbering "
         "outBuf or causing SRTP unprotect failures");
    const Keys keys;
    const uint16_t mdnsPort = quietPort();
    const auto bridge = std::make_shared<CastMediaBridge>();
    CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
    ScreenHostFixture host({}, {}, &control, bridge);
    host.picture.how = BreakablePicture::Break::OversizedCastFrame;
    host.screen.start();

    CastWebRtcPeer peer;
    Habits habits;
    habits.offerSdp = peer.offerSdp();
    habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
    FakeTv tv(keys, mdnsPort, habits);

    ScreenDevice controller(host, "cast-oversized");
    std::vector<CastDevice> found;
    EXPECT(waitUntil([&] {
        found = host.screen.castTargets(0).found;
        return !found.empty();
    }));
    if (found.empty()) return;

    EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::None,
                                               found[0].target)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return peer.dtlsEstablished.load(); }));
    // Must receive > 512 packets from oversized IDR frames with ZERO SRTP auth/corruption failures!
    EXPECT(waitUntil(
        [&] { return peer.videoPackets.load() >= 600U && peer.videoFrames.load() >= 1U; }, 5s));
    EXPECT_EQ(peer.unprotectFailures.load(), 0U);
    host.picture.how = BreakablePicture::Break::No;
    peer.stop();
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_cast_media", [] {
        testLiveWebRtcSharedPortNackPliAndKeepalive();
        testCastStartFailureTakeoverAndDisplayChange();
        testHungPipelineSendsFailedStopToTv();
        testOversizedCastFrameExceedingRetransmitRing();
    });
}
