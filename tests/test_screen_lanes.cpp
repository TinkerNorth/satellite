// SPDX-License-Identifier: LGPL-3.0-or-later
// The media lane in motion: the real socket on loopback, both hot threads, the
// synthetic picture and sound, and a viewer behind a relay that can lose, narrow and
// move the path.
#include "adapters/screen/gf_kernel.h"
#include "adapters/screen/pc_sound_feed.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "net/screen_lanes.h"
#include "net/udp_media_socket.h"
#include "picture_port_duties.h"
#include "screen_lane_viewer.h"
#include "test_env.h"
#include "test_util.h"

#include <sodium.h>

#include <climits>
#include <cstdlib>
#include <iostream>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;

namespace {

Bytes syntheticFrame(const VideoHeader& header) {
    Bytes out(header.frameBytes);
    SyntheticPicture::fill(out, header.frame, header.refFrame == 0);
    return out;
}

struct Host {
    UdpMediaSocket socket;
    ScreenLanes lanes{socket, fastestGfKernel().multiplyAdd, {}};
    SyntheticPicture picture;
    SyntheticSound sound;
    std::optional<PcSoundFeed> feed;

    Host() {
        std::string error;
        EXPECT(lanes.start(0, error));
        EXPECT_EQ(error, std::string());
    }
    ~Host() {
        picture.stop();
        sound.stop();
        lanes.stop();
    }

    // The streams that closed since, forgotten as their owner would.
    std::vector<ScreenLanes::Closed> collect() {
        std::vector<ScreenLanes::Closed> closed = lanes.closed();
        if (!closed.empty()) {
            picture.stop();
            sound.stop();
        }
        for (const ScreenLanes::Closed& stream : closed) lanes.forget(stream.streamId);
        lanes.reclaim();
        return closed;
    }

    static StreamOffer offer(uint32_t id, bool wireless = false) {
        StreamOffer out;
        out.id = nativeStreamId(id);
        randombytes_buf(out.pairingKey.data(), out.pairingKey.size());
        randombytes_buf(out.salt.data(), out.salt.size());
        randombytes_buf(out.viewerSalt.data(), out.viewerSalt.size());
        out.reportEveryFrames = wireless ? 4 : 1;
        return out;
    }
    ScreenLane* open(const StreamOffer& offer, uint16_t viewerPort, SilenceLimits silence = {}) {
        LaneSetup setup;
        setup.streamId = offer.id;
        setup.cipher = offer.cipher;
        setup.hostToClient = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::HostToClient, offer.id);
        setup.clientToHost = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::ClientToHost, offer.id);
        setup.viewer = loopback(viewerPort);
        setup.wireless = offer.reportEveryFrames > 1;
        setup.silence = silence;
        return lanes.open(setup);
    }
    void show(uint32_t stream, uint64_t startBps = 10'000'000) {
        const VideoParams video{VideoCodec::H264, 1280, 720, 60};
        SendLimits limits;
        limits.bitrate = {16'666, startBps, 1'000'000, 60'000'000};
        limits.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        limits.maxReferenceDistance = picture.support().maxReferenceDistance;
        limits.wireless = false;
        PictureLink* link = lanes.setPicture(nativeStreamId(stream), picture, limits);
        EXPECT(link != nullptr);
        if (link != nullptr) picture.start({video, startBps, STREAM_MAX_FRAME_BYTES}, *link);
    }
    void play(ScreenLane& lane) {
        std::optional<PcSoundEncoder> encoder = PcSoundEncoder::create(2);
        EXPECT(encoder.has_value());
        if (!encoder) return;
        feed.emplace(std::move(*encoder), lane.sound, lanes.senderWake());
        lanes.setSound(lane.streamId, true);
        EXPECT(sound.start(*feed).started);
    }
};

// A stream with a viewer on the far side of a relay.
struct Watched {
    StreamOffer offer;
    LossyRelay relay;
    TestSocket socket;
    ScreenLane* lane;
    LaneViewer viewer;

    Watched(Host& host, uint32_t id, bool wireless = false, SilenceLimits silence = {},
            bool startCutDown = false)
        : offer(Host::offer(id, wireless)), relay(host.lanes.port()),
          lane((relay.cutDown = startCutDown, relay.setViewerPort(socket.port()),
                host.open(offer, relay.hostSide(), silence))),
          viewer(offer, socket, relay.viewerSide(), syntheticFrame) {
        EXPECT(lane != nullptr);
    }
};

void testFramesArrive() {
    TEST("a stream opens by itself and its frames arrive whole, in datagrams of the probed size");
    Host host;
    Watched w(host, 101);
    host.show(101);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 90; }));
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
    EXPECT_EQ(w.viewer.refused.load(), 0U);
    EXPECT_EQ(w.viewer.repeatedNumbers.load(), 0U);
    EXPECT_EQ(w.viewer.unsealed.load(), 0U);
    EXPECT_EQ(w.viewer.keyframes.load(), 1U);
    EXPECT_EQ(w.viewer.largest.load(), uint32_t{MEDIA_DATAGRAM_MAX_BYTES});
    // One for each frame, less those a late thread put together.
    const LaneCounters& counted = host.lanes.counters();
    EXPECT_TELLING(waitUntil([&] { return counted.reportsReceived > 30; }),
                   "reports " << w.viewer.reports << " sent, " << counted.reportsReceived
                              << " received; frames " << w.viewer.frames << "; datagrams "
                              << w.viewer.datagrams << " seen, " << counted.datagramsReceived
                              << " received; refused " << counted.refusedReplay << " replays, "
                              << counted.refusedTag << " tags, " << counted.refusedMalformed
                              << " malformed, " << counted.refusedUnknownStream << " unknown");
    EXPECT(w.lane->status.roundTripUs > 0);

    TEST("a ping is answered, and the time it waited is in the answer");
    // One of them at once: a machine can always keep a thread waiting.
    EXPECT(waitUntil([&] { return w.viewer.shortestPongWaitUs < 50'000; }));

    TEST("a still screen sends no frame, and IDLE names the newest");
    host.picture.setStill(true);
    EXPECT(settles(w.viewer.frames, 100ms));
    const uint32_t frames = w.viewer.frames;
    const uint32_t idles = w.viewer.idles;
    EXPECT(waitUntil([&] { return w.viewer.idles >= idles + 3; }));
    EXPECT(w.viewer.frames <= frames + 1);
    EXPECT_EQ(w.viewer.idleFrame.load(), w.viewer.newestFrame.load());

    TEST("a screen that cannot be captured is said as such, and comes back");
    host.picture.setBlocked(true);
    EXPECT(waitUntil([&] { return w.viewer.idleState == IDLE_STATE_BLOCKED; }));
    host.picture.setBlocked(false);
    host.picture.setStill(false);
    const uint32_t before = w.viewer.frames;
    EXPECT(waitUntil([&] { return w.viewer.frames > before + 5; }));

    TEST("END says why, three times, and the stream leaves the table");
    host.lanes.end(nativeStreamId(101), EndReason::TakenOver);
    EXPECT(waitUntil([&] { return w.viewer.ends == 3; }));
    EXPECT_EQ(w.viewer.endReason.load(), uint32_t{5});
    host.picture.stop();
    std::vector<ScreenLanes::Closed> closed;
    EXPECT(waitUntil([&] {
        closed = host.collect();
        return !closed.empty();
    }));
    EXPECT(closed.size() == 1 && closed[0].streamId == nativeStreamId(101) &&
           closed[0].reason == EndReason::TakenOver);
    EXPECT_EQ(host.lanes.liveCount(), size_t{0});
}

void testKnock() {
    TEST("before the viewer is heard it gets the small knock and nothing else, END included");
    Host host;
    const StreamOffer offer = Host::offer(7);
    TestSocket deaf;
    const auto opened = SteadyClock::now();
    host.open(offer, deaf.port());
    host.show(7);
    size_t largest = 0;
    int knocks = 0;
    const auto listen = [&](std::chrono::milliseconds time, int enough = INT_MAX) {
        const auto until = SteadyClock::now() + time;
        while (knocks < enough && SteadyClock::now() < until) {
            if (const auto bytes = deaf.receive()) {
                largest = std::max(largest, bytes->size());
                knocks++;
            }
        }
    };
    listen(5s, 6);
    EXPECT_EQ(knocks, 6);
    // Every 50 ms, the first at once; a busy machine can only make it slower.
    EXPECT(SteadyClock::now() - opened >= 245ms);
    EXPECT_EQ(largest, MEDIA_OVERHEAD_BYTES + PROBE_MIN_BYTES);
    knocks = 0;
    host.lanes.end(nativeStreamId(7), EndReason::Stopped);
    listen(100ms);
    EXPECT(knocks <= 1);
    EXPECT(waitUntil([&] { return !host.collect().empty(); }));

    TEST("what a viewer sends opens nothing: its address has to answer a PROBE");
    Watched w(host, 8, false, {}, true);
    host.show(8);
    const uint64_t heard = host.lanes.counters().datagramsReceived;
    EXPECT(waitUntil([&] { return host.lanes.counters().datagramsReceived >= heard + 5; }));
    EXPECT(!w.lane->status.opened);
    EXPECT_EQ(w.lane->status.framesSent.load(), 0U);
    w.relay.cutDown = false;
    EXPECT(waitUntil([&] { return w.lane->status.opened && w.viewer.frames >= 5; }));

    TEST("a stream whose address is never proven ends as viewerLost, without END");
    TestSocket mute;
    ScreenLane* lost = host.open(Host::offer(9), mute.port(), {100'000, 400'000});
    EXPECT(lost != nullptr);
    std::vector<ScreenLanes::Closed> closed;
    largest = 0;
    EXPECT(waitUntil([&] {
        while (const auto bytes = mute.receive()) largest = std::max(largest, bytes->size());
        closed = host.collect();
        return !closed.empty();
    }));
    EXPECT(closed.size() == 1 && closed[0].streamId == nativeStreamId(9) &&
           closed[0].reason == EndReason::ViewerLost);
    while (const auto bytes = mute.receive()) largest = std::max(largest, bytes->size());
    EXPECT_EQ(largest, UNPADDED_PROBE_BYTES);
}

void testSilentAtTheProvenAddress() {
    TEST("a viewer that sends from a new address and never answers there keeps nothing alive");
    Host host;
    Watched w(host, 72, false, {200'000, 600'000});
    host.show(72);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 10; }));
    TestSocket third;
    w.relay.cutUp = true;
    std::vector<ScreenLanes::Closed> closed;
    uint32_t asked = 0;
    EXPECT(waitUntil([&] {
        third.sendTo(host.lanes.port(), w.viewer.sealPing());
        while (third.receive()) asked++;
        closed = host.collect();
        return !closed.empty();
    }));
    EXPECT(asked > 0);
    EXPECT(closed.size() == 1 && closed[0].reason == EndReason::ViewerLost);
}

void testStrangeAddress() {
    TEST("a good datagram from a third address gets one unpadded PROBE there and moves nothing");
    Host host;
    Watched w(host, 71);
    host.show(71);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 10; }));
    TestSocket third;
    const uint64_t receivedBefore = host.lanes.counters().datagramsReceived;
    third.sendTo(host.lanes.port(), w.viewer.sealPing());
    std::optional<Bytes> answer;
    EXPECT(waitUntil([&] { return (answer = third.receive()).has_value(); }));
    EXPECT(answer && answer->size() == UNPADDED_PROBE_BYTES);
    // A second PING from the same unproven address within 50 ms gets no PONG (and no PROBE).
    third.sendTo(host.lanes.port(), w.viewer.sealPing());
    EXPECT(
        waitUntil([&] { return host.lanes.counters().datagramsReceived >= receivedBefore + 2; }));
    std::this_thread::sleep_for(25ms);
    EXPECT(!third.receive());
    const uint32_t frames = w.viewer.frames;
    EXPECT(waitUntil([&] { return w.viewer.frames >= frames + 20; }));
    EXPECT(!third.receive());

    TEST("PINGs as fast as they can be sent get at most 25 PONGs in any second");
    const uint32_t pongs = w.viewer.pongs;
    const auto since = SteadyClock::now();
    const uint64_t unanswered = host.lanes.counters().pingsUnanswered;
    TestSocket& viewer = w.socket;
    EXPECT(waitUntil([&] {
        for (int i = 0; i < 10; i++) viewer.sendTo(w.relay.viewerSide(), w.viewer.sealPing());
        return host.lanes.counters().pingsUnanswered >= unanswered + 100;
    }));
    const auto seconds =
        std::chrono::duration_cast<std::chrono::seconds>(SteadyClock::now() - since).count();
    EXPECT_TELLING(w.viewer.pongs - pongs <= 25U * (static_cast<uint32_t>(seconds) + 2),
                   w.viewer.pongs - pongs << " in " << seconds << " whole seconds");
}

void testNoReports() {
    TEST("a viewer that only PINGs gets IDLE and sound, and no frames; a report brings them back");
    Host host;
    Watched w(host, 81);
    if (w.lane == nullptr) return;
    host.show(81);
    host.play(*w.lane);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    const uint32_t asked = w.viewer.keyframesAsked; // the first report asks, before a frame
    w.viewer.neverReports = true;
    EXPECT(settles(w.viewer.frames, 200ms));
    const uint32_t frames = w.viewer.frames;
    const uint32_t idles = w.viewer.idles;
    const uint32_t sounds = w.viewer.sounds;
    EXPECT(waitUntil([&] { return w.viewer.idles >= idles + 10; }));
    EXPECT_EQ(w.viewer.frames.load(), frames);
    EXPECT(w.viewer.sounds > sounds);
    EXPECT(w.lane->status.opened);
    w.viewer.neverReports = false;
    EXPECT(waitUntil([&] { return w.viewer.frames >= frames + 30; }));
    EXPECT_EQ(w.viewer.keyframesAsked.load(), asked);
}

void testSlowViewer() {
    TEST("a decoder slower than the stream: frames come at its own rate and do not pile up");
    Host host;
    Watched w(host, 91);
    host.show(91);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    EXPECT_EQ(w.lane->status.orderedFps.load(), 60U);
    const uint32_t asked = w.viewer.keyframesAsked;
    w.viewer.decodeTakesUs = 22'000; // 45 a second
    EXPECT(waitUntil([&] {
        const uint32_t fps = w.lane->status.orderedFps;
        return fps >= 30 && fps <= 45;
    }));
    // Whole stretches of it. A machine that kept a thread waiting makes a new try.
    EXPECT_TELLING(waitUntil([&] {
                       w.viewer.waiting = 0;
                       const uint32_t from = w.viewer.frames;
                       return waitUntil([&] { return w.viewer.frames >= from + 40; }) &&
                              w.viewer.waiting <= 2;
                   }),
                   "waiting " << w.viewer.waiting << " at " << w.lane->status.orderedFps);
    EXPECT_EQ(host.lanes.counters().framesSkipped.load(), 0U);
    EXPECT_EQ(w.viewer.keyframesAsked.load(), asked);
    EXPECT_EQ(w.viewer.keyframes.load(), 1U);

    TEST("a decoder that is fast again gets the stream's own rate back");
    w.viewer.decodeTakesUs = 3'000;
    EXPECT(w.lane->status.behind);
    EXPECT(waitUntil([&] { return w.lane->status.orderedFps == 60; }, 120s));
    EXPECT(waitUntil([&] { return !w.lane->status.behind; }, 120s));
    EXPECT_EQ(w.lane->status.orderedFps.load(), 60U);
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
}

void testStillDuty() {
    TEST("the synthetic picture gives its last picture again, small and from the frame before");
    SyntheticPicture picture;
    picture.setStill(true);
    OneOrderSink sink;
    EXPECT(picture.start({{VideoCodec::H264, 1280, 720, 60}, 30'000'000, 4 * 1024 * 1024}, sink)
               .started);
    expectTheLastPictureAgain(picture, sink);
    picture.stop();
}

void testStillPicture() {
    TEST("a decoder that holds two pictures back shows the last change of a screen that stops");
    Host host;
    Watched w(host, 95);
    w.viewer.holdsBack = 2;
    host.show(95);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    host.picture.setStill(true);
    // The PC goes still only when the picture left the decoder, so IDLE is the proof.
    const uint32_t idles = w.viewer.idles;
    EXPECT(waitUntil([&] { return w.viewer.idles >= idles + 5; }));
    const uint32_t newest = w.viewer.newestFrame;
    EXPECT_TELLING(w.viewer.shown + 2 >= newest && w.viewer.shown > 0,
                   w.viewer.shown << " shown of " << newest);
    EXPECT_EQ(w.viewer.idleFrame.load(), newest);
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);

    TEST("a viewer with no decoder at all is sent sixteen repeats, and then IDLE");
    Watched blind(host, 96);
    host.picture.stop();
    host.picture.setStill(false);
    blind.viewer.neverDecodes = true;
    host.show(96);
    EXPECT(waitUntil([&] { return blind.viewer.frames >= 30; }));
    // A picture that comes late is repeated until it is there, on a slow machine at any
    // time and here on purpose; the one that then comes has sixteen of its own.
    host.picture.setStill(true);
    EXPECT(waitUntil([&] { return blind.viewer.repeats >= 3; }));
    host.picture.setStill(false);
    EXPECT(waitUntil([&] { return blind.viewer.repeats == 0; }));
    host.picture.setStill(true);
    EXPECT(waitUntil([&] { return blind.viewer.repeats >= 16; }));
    EXPECT(settles(blind.viewer.frames, 200ms));
    EXPECT_EQ(blind.viewer.repeats.load(), 16U);
    const uint32_t after = blind.viewer.idles;
    EXPECT(waitUntil([&] { return blind.viewer.idles >= after + 3; }));
    host.picture.stop();
}

void testLoss() {
    TEST("light loss: parity rebuilds frames and nothing wrong is shown");
    Host host;
    Watched w(host, 21);
    host.show(21);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    w.relay.loseDownPercent = 3;
    const uint32_t before = w.viewer.newestFrame;
    EXPECT(waitUntil([&] { return w.viewer.newestFrame >= before + 120; }));
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
    EXPECT(waitUntil([&] { return w.lane->status.lossPerMillion > 5'000; }));

    TEST("a gap no parity covers is answered, and the picture goes on");
    w.relay.loseDownPercent = 0;
    w.relay.loseLargeDownOnce = 60;
    EXPECT(waitUntil([&] { return w.relay.loseLargeDownOnce == 0; }));
    const uint32_t resumed = w.viewer.newestFrame;
    EXPECT(waitUntil([&] { return w.viewer.newestFrame >= resumed + 30; }));
    EXPECT(w.viewer.repairShards > 0 || w.viewer.keyframes > 1 ||
           host.lanes.counters().framesSent > w.viewer.frames);
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
}

void testNarrowPath() {
    TEST("the path narrows: the rate falls under it and frames still arrive");
    Host host;
    Watched w(host, 31);
    host.show(31, 20'000'000);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 60; }, 40s));
    // Well above what is left after. A busy machine delays the relay itself, which the
    // controller answers with a cut and then climbs back from.
    EXPECT(waitUntil([&] { return w.lane->status.bitsPerSecond >= 12'000'000; }, 40s));
    w.relay.bitsPerSecond = 8'000'000;
    EXPECT(waitUntil([&] { return w.lane->status.bitsPerSecond < 8'000'000; }, 40s));
    const uint32_t before = w.viewer.newestFrame;
    EXPECT(waitUntil([&] { return w.viewer.newestFrame >= before + 60; }, 40s));
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
}

void testSilence() {
    TEST("a viewer silent for two seconds is sent nothing; heard again, it gets a keyframe");
    Host host;
    Watched w(host, 41);
    host.show(41);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    const auto cutAt = SteadyClock::now();
    w.relay.cutUp = true;
    // A frame every 17 ms, or an IDLE every 100, for as long as it is sent anything.
    EXPECT(settles(w.relay.arrivedAtHostSide, 300ms));
    EXPECT(SteadyClock::now() - cutAt > 1500ms); // the last it said was before the cut
    const uint32_t keyframes = w.viewer.keyframes;
    const uint32_t frames = w.viewer.frames;
    w.relay.cutUp = false;
    EXPECT(waitUntil([&] { return w.viewer.frames > frames + 10; }));
    EXPECT(w.viewer.keyframes > keyframes);

    TEST("silent for ten seconds: the stream ends as viewerLost");
    w.viewer.quiet = true;
    std::vector<ScreenLanes::Closed> closed;
    EXPECT(waitUntil([&] {
        closed = host.collect();
        return !closed.empty();
    }));
    EXPECT(closed.size() == 1 && closed[0].reason == EndReason::ViewerLost);
}

void testAddress() {
    TEST("a viewer whose address changes is followed");
    Host host;
    Watched w(host, 51);
    host.show(51);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    // Sealed now and sent later: a datagram the network delayed.
    const Bytes delayed = w.viewer.sealPing();
    w.relay.sendFromMoved = true;
    EXPECT(waitUntil([&] { return w.relay.arrivedAtMoved > 100; }));

    TEST("an older datagram from the old address does not pull the stream back");
    std::this_thread::sleep_for(20ms);
    const uint64_t accepted = host.lanes.counters().datagramsReceived;
    TestSocket old;
    old.sendTo(host.lanes.port(), delayed);
    EXPECT(waitUntil([&] { return host.lanes.counters().datagramsReceived > accepted; }));
    uint32_t moved = w.relay.arrivedAtMoved;
    EXPECT(waitUntil([&] { return w.relay.arrivedAtMoved > moved + 100; }));
    EXPECT(!old.receive());

    TEST("a late PROBE_ACK from the address before does not pull the stream back");
    {
        Host lateHost;
        const StreamOffer offer = Host::offer(52);
        const MediaKeyBytes h2c = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                                 MediaDirection::HostToClient, offer.id);
        const MediaKeyBytes c2h = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                                 MediaDirection::ClientToHost, offer.id);
        MediaOpener opener(offer.cipher, h2c, offer.id);
        MediaSealer sealer(offer.cipher, c2h, offer.id);
        const auto sealInner = [&](std::span<const uint8_t> inner) {
            Bytes d(inner.size() + MEDIA_OVERHEAD_BYTES);
            std::copy(inner.begin(), inner.end(), d.begin() + MEDIA_CLEAR_HEADER_BYTES);
            EXPECT(sealer.seal(d).has_value());
            return d;
        };
        const auto readProbe =
            [&](TestSocket& sock) -> std::optional<std::pair<ProbeMessage, size_t>> {
            std::optional<std::pair<ProbeMessage, size_t>> found;
            waitUntil([&] {
                while (auto pkt = sock.receive()) {
                    const size_t sz = pkt->size();
                    const auto open = opener.open(*pkt);
                    if (!open) continue;
                    if (const auto probe = decodeProbe(open->inner)) {
                        found = {*probe, sz};
                        return true;
                    }
                }
                return false;
            });
            return found;
        };
        TestSocket sockA;
        TestSocket sockB;
        ScreenLane* lane = lateHost.open(offer, sockA.port());
        EXPECT(lane != nullptr);
        // Prove address A first.
        const auto probeA = readProbe(sockA);
        EXPECT(probeA.has_value());
        if (!probeA) return;
        std::array<uint8_t, PROBE_ACK_BYTES> ackBuf{};
        size_t ackLen = encodeProbeAck(
            {probeA->first.probeId, static_cast<uint16_t>(probeA->second), probeA->first.token},
            ackBuf);
        sockA.sendTo(lateHost.lanes.port(), sealInner({ackBuf.data(), ackLen}));
        EXPECT(waitUntil([&] { return lane->status.sendsTo.load().port == sockA.port(); }));
        // Trigger a second probe to A and pre-seal its PROBE_ACK (older packet number),
        // then prove address B with a newer packet number, and only afterwards deliver A's ack.
        lateHost.show(52);
        const auto paddedA = readProbe(sockA);
        EXPECT(paddedA.has_value());
        if (!paddedA) return;
        ackLen = encodeProbeAck(
            {paddedA->first.probeId, static_cast<uint16_t>(paddedA->second), paddedA->first.token},
            ackBuf);
        const Bytes staleAckFromA = sealInner({ackBuf.data(), ackLen});
        // Now move to B with a newer packet number.
        std::array<uint8_t, 64> pingBuf{};
        const size_t pingLen = encodePing({1, 1}, pingBuf);
        sockB.sendTo(lateHost.lanes.port(), sealInner({pingBuf.data(), pingLen}));
        const auto probeB = readProbe(sockB);
        EXPECT(probeB.has_value());
        if (!probeB) return;
        ackLen = encodeProbeAck(
            {probeB->first.probeId, static_cast<uint16_t>(probeB->second), probeB->first.token},
            ackBuf);
        sockB.sendTo(lateHost.lanes.port(), sealInner({ackBuf.data(), ackLen}));
        EXPECT(waitUntil([&] { return lane->status.sendsTo.load().port == sockB.port(); }));
        // Deliver A's older PROBE_ACK: stream must stay at B!
        const uint64_t recvBefore = lateHost.lanes.counters().datagramsReceived;
        sockA.sendTo(lateHost.lanes.port(), staleAckFromA);
        EXPECT(waitUntil([&] { return lateHost.lanes.counters().datagramsReceived > recvBefore; }));
        std::this_thread::sleep_for(50ms);
        EXPECT_EQ(lane->status.sendsTo.load().port, sockB.port());
    }

    TEST("until a report measures it, the proof time is the round trip for ReportWatch");
    {
        Host farHost;
        const StreamOffer offer = Host::offer(53);
        const MediaKeyBytes h2c = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                                 MediaDirection::HostToClient, offer.id);
        const MediaKeyBytes c2h = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                                 MediaDirection::ClientToHost, offer.id);
        MediaOpener opener(offer.cipher, h2c, offer.id);
        MediaSealer sealer(offer.cipher, c2h, offer.id);
        TestSocket viewerSock;
        ScreenLane* lane = farHost.open(offer, viewerSock.port());
        EXPECT(lane != nullptr);
        farHost.show(53);
        // Catch the first knock, hold 400 ms before answering so proof took >= 400 ms.
        std::optional<std::pair<ProbeMessage, size_t>> knock;
        EXPECT(waitUntil([&] {
            while (auto pkt = viewerSock.receive()) {
                const size_t sz = pkt->size();
                if (const auto open = opener.open(*pkt)) {
                    if (const auto p = decodeProbe(open->inner)) {
                        knock = {*p, sz};
                        return true;
                    }
                }
            }
            return false;
        }));
        EXPECT(knock.has_value());
        if (!knock) return;
        std::this_thread::sleep_for(400ms);
        std::array<uint8_t, PROBE_ACK_BYTES> ackBuf{};
        const size_t ackLen = encodeProbeAck(
            {knock->first.probeId, static_cast<uint16_t>(knock->second), knock->first.token},
            ackBuf);
        Bytes ack(ackLen + MEDIA_OVERHEAD_BYTES);
        std::copy_n(ackBuf.begin(), ackLen, ack.begin() + MEDIA_CLEAR_HEADER_BYTES);
        EXPECT(sealer.seal(ack).has_value());
        viewerSock.sendTo(farHost.lanes.port(), ack);
        EXPECT(waitUntil([&] { return lane->status.opened.load(); }));
        // Send NO reports. With proofTookUs >= 400 ms, frames must keep going past 250 ms
        // (up to ~650 ms), whereas without proofTookUs they would stop at 250 ms.
        std::this_thread::sleep_for(320ms);
        const uint64_t at320ms = lane->status.framesSent.load();
        std::this_thread::sleep_for(150ms);
        EXPECT_TELLING(lane->status.framesSent.load() > at320ms,
                       "frames stopped at " << at320ms << " instead of continuing past 250 ms");
    }

    TEST("a forged or repeated datagram from a third address moves nothing, and is counted");
    TestSocket third;
    const std::vector<Bytes> sent = w.relay.sentUp();
    const uint64_t replays = host.lanes.counters().refusedReplay;
    third.sendTo(host.lanes.port(), sent.back());
    Bytes forged = sent.back();
    forged[4] = 1; // a packet number far ahead, under a tag that is not its own
    const uint64_t tags = host.lanes.counters().refusedTag;
    third.sendTo(host.lanes.port(), forged);
    Bytes stranger = sent.back();
    stranger[0] = static_cast<uint8_t>(stranger[0] + 1);
    const uint64_t unknown = host.lanes.counters().refusedUnknownStream;
    third.sendTo(host.lanes.port(), stranger);
    const uint64_t malformed = host.lanes.counters().refusedMalformed;
    third.sendTo(host.lanes.port(), Bytes(5));
    EXPECT(waitUntil([&] {
        const LaneCounters& c = host.lanes.counters();
        return c.refusedReplay > replays && c.refusedTag > tags &&
               c.refusedUnknownStream > unknown && c.refusedMalformed > malformed;
    }));
    moved = w.relay.arrivedAtMoved;
    EXPECT(waitUntil([&] { return w.relay.arrivedAtMoved > moved + 100; }));
    EXPECT(!third.receive());
}

void testSound() {
    TEST("sound alone: every packet in order, and IDLE with no frame to name");
    Host host;
    Watched w(host, 61, true);
    if (w.lane == nullptr) return;
    host.play(*w.lane);
    EXPECT(waitUntil([&] { return w.viewer.sounds >= 200; }));
    EXPECT_EQ(w.viewer.soundGaps.load(), 0U);
    EXPECT(w.viewer.redundantSounds >= 190);
    EXPECT(waitUntil([&] { return w.viewer.idles >= 3; }));
    EXPECT_EQ(w.viewer.idleFrame.load(), 0U);

    TEST("a silent PC sends no sound and the stream stays alive");
    host.sound.setSilent(true);
    EXPECT(settles(w.viewer.sounds, 100ms));
    const uint32_t sounds = w.viewer.sounds;
    const uint32_t idles = w.viewer.idles;
    EXPECT(waitUntil([&] { return w.viewer.idles >= idles + 3; }));
    EXPECT_EQ(w.viewer.sounds.load(), sounds);
    host.sound.setSilent(false);
    EXPECT(waitUntil([&] { return w.viewer.sounds > sounds + 20; }));
    EXPECT_EQ(w.viewer.soundGaps.load(), 0U);

    TEST("the same stream gains a picture, loses it and gains it again: frame numbers go on");
    host.show(61);
    EXPECT(waitUntil([&] { return w.viewer.frames >= 30; }));
    host.picture.stop();
    host.lanes.clearPicture(nativeStreamId(61));
    EXPECT(waitUntil([&] { return w.viewer.idleFrame == 0 && w.viewer.idles > idles + 5; }));
    const uint32_t newest = w.viewer.newestFrame;
    host.show(61);
    EXPECT(waitUntil([&] { return w.viewer.newestFrame >= newest + 30; }));
    EXPECT_EQ(w.viewer.wrongFrames.load(), 0U);
}

void testPortAlone() {
    TEST("the lane's port is its own: no other socket takes it, on any address");
    UdpMediaSocket ours;
    std::string error;
    EXPECT(ours.open(0, error));
    const auto takes = [&ours](uint32_t address, bool reuse) {
        const SOCKET other = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        const int on = reuse ? 1 : 0;
        setsockopt(other, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(address);
        to.sin_port = htons(ours.port());
        const bool taken = bind(other, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0;
        closesocket(other);
        return taken;
    };
    EXPECT(!takes(INADDR_LOOPBACK, false));
    EXPECT(!takes(INADDR_ANY, false));
#ifdef _WIN32
    // Where a socket that asks for reuse needs nobody's leave.
    EXPECT(!takes(INADDR_LOOPBACK, true));
    EXPECT(!takes(INADDR_ANY, true));
#endif

    TEST("and a port somebody holds on one address is taken, and said to be");
    const TestSocket squatter;
    UdpMediaSocket late;
    EXPECT_TELLING(!late.open(squatter.port(), error), "opened " << late.port());
    EXPECT(error.starts_with("bind failed with error "));
}

void testPortIsHeld() {
    TEST("a port is said to be held, whoever holds it and however, until it is let go");
    const auto expectHeld = [](uint16_t port) {
        EXPECT_TELLING(netUdpPortIsHeld(port), "taking it gave error " << netTryUdpPort(port));
    };
    const TestSocket onOneAddress;
    expectHeld(onOneAddress.port());

    const SOCKET shared = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const int on = 1;
    setsockopt(shared, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in any{};
    any.sin_family = AF_INET;
    socklen_t length = sizeof(any);
    EXPECT(bind(shared, reinterpret_cast<sockaddr*>(&any), sizeof(any)) == 0);
    EXPECT(getsockname(shared, reinterpret_cast<sockaddr*>(&any), &length) == 0);
    expectHeld(ntohs(any.sin_port));
    closesocket(shared);

    UdpMediaSocket alone;
    std::string error;
    EXPECT(alone.open(0, error));
    const uint16_t port = alone.port();
    expectHeld(port);
    alone.close();
    EXPECT_TELLING(!netUdpPortIsHeld(port), "taking it gave error " << netTryUdpPort(port));
    EXPECT_TELLING(alone.open(port, error), error); // the looks kept nothing
}

void testRealSocketNeverBlocks() {
    TEST("a real socket with little room and nobody reading is offered far more, and never blocks");
    UdpMediaSocket ours;
    std::string error;
    EXPECT(ours.open(0, error));
    EXPECT(ours.sendBufferBytes() >= size_t{128} * 1024);
    ours.setSendBuffer(size_t{8} * 1024);
    EXPECT_TELLING(ours.sendBufferBytes() < size_t{128} * 1024, ours.sendBufferBytes());
    // A machine of the test's own network that is not there, where one is known: the
    // only receiver behind which a system keeps what it was given. On loopback the
    // datagrams are the receiver's the moment they are sent, and are dropped there.
    const auto absent = satellite::test::environmentValue("SATELLITE_TEST_ABSENT_NEIGHBOUR");
    const TestSocket deaf;
    MediaAddress to = loopback(deaf.port());
    if (absent) EXPECT_EQ(inet_pton(AF_INET, absent->c_str(), &to.ipv4), 1);
    const Bytes payload(1'200, 7);
    std::vector<OutgoingDatagram> run(32, OutgoingDatagram{to, payload});
    bool full = false;
    auto longest = SteadyClock::duration::zero();
    for (int i = 0; i < 100 && !full; i++) {
        const auto from = SteadyClock::now();
        full = ours.send(run).full;
        longest = std::max(longest, SteadyClock::now() - from);
    }
    std::cout << "    room " << ours.sendBufferBytes() << ", full " << full << "\n";
    EXPECT(longest < 1s);
    if (absent) {
        EXPECT(full);
        EXPECT(!ours.waitForRoom(0us));
    }
    EXPECT(waitUntil([&] { return ours.waitForRoom(100ms); }));
    EXPECT(!ours.send(std::span(run).first(1)).full);
}

void testTable() {
    TEST("MAX_LANES (16) streams at most, and an ended one makes room");
    Host host;
    std::vector<StreamOffer> offers;
    TestSocket nobody;
    for (uint32_t id = 1; id <= MAX_LANES; id++) {
        EXPECT(host.open(Host::offer(id), nobody.port()) != nullptr);
    }
    EXPECT(host.open(Host::offer(static_cast<uint32_t>(MAX_LANES + 1)), nobody.port()) == nullptr);
    host.lanes.end(nativeStreamId(2), EndReason::Stopped);
    EXPECT(waitUntil([&] { return !host.collect().empty(); }));
    EXPECT(host.open(Host::offer(static_cast<uint32_t>(MAX_LANES + 1)), nobody.port()) != nullptr);
}

void testNativeStreamIdRange() {
    TEST("native stream IDs always carry the top two bits set for RFC 7983 demux");
    for (int i = 0; i < 10'000; ++i) {
        const uint32_t id = nativeStreamId(randombytes_random());
        EXPECT(isNativeStreamId(id));
        const auto firstWireByte = static_cast<uint8_t>(id >> 24U);
        EXPECT(firstWireByte >= 192U);
    }

    TEST("LanePicture packs userCapBps + PacingMode into a single lock-free 64-bit atomic");
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    const std::array<uint64_t, 4> caps = {0ULL, 10'000'000ULL, 250'000'000ULL,
                                          LanePicture::RATE_CAP_MASK};
    const std::array<PacingMode, 3> modes = {PacingMode::Balanced, PacingMode::LowestLatency,
                                             PacingMode::Smooth};
    for (const uint64_t cap : caps) {
        for (const PacingMode mode : modes) {
            const uint64_t packed = LanePicture::packRateTuning(cap, mode);
            EXPECT_EQ(LanePicture::unpackUserCapBps(packed), cap);
            EXPECT(LanePicture::unpackPacingMode(packed) == mode);
        }
    }
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_lanes", [] {
        testKnock();
        testFramesArrive();
        testLoss();
        testNarrowPath();
        testSilence();
        testAddress();
        testStrangeAddress();
        testSilentAtTheProvenAddress();
        testNoReports();
        testSlowViewer();
        testStillDuty();
        testStillPicture();
        testSound();
        testTable();
        testNativeStreamIdRange();
        testPortAlone();
        testPortIsHeld();
        testRealSocketNeverBlocks();
    });
}
