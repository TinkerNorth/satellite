// SPDX-License-Identifier: LGPL-3.0-or-later
// The sender's decisions against a viewer that follows the contract, over a path
// with a rate, a delay, loss and gaps. Every datagram is the lane's own bytes and
// every decoded frame is compared with the one that was sent.
#include "screen_viewer_model.h"

#include "adapters/screen/gf_kernel.h"
#include "core/screen/frame_parity.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/send_controller.h"
#include "test_util.h"

#include <sodium.h>

#include <cstdio>
#include <string>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

constexpr uint64_t STEP_US = 100;
constexpr uint64_t SECOND_US = 1'000'000;
constexpr uint64_t MBPS = 1'000'000;

SendLimits limitsAt(uint32_t fps, uint64_t startBps) {
    SendLimits limits;
    limits.bitrate = {static_cast<uint32_t>(SECOND_US / fps), startBps, 2 * MBPS, 150 * MBPS};
    return limits;
}

struct Cut {
    uint64_t atUs = 0;
    uint64_t before = 0;
    uint64_t after = 0;
};

class Simulation {
  public:
    Simulation(const SendLimits& limits, const PathShape& shape, uint32_t reportEveryFrames = 1)
        : schedule(limits, 0, watchFrom(1'000, 2 * shape.delayUs)),
          controller(schedule.controller()), down(shape, 11), up(shape, 12),
          viewer(reportEveryFrames, limits.bitrate.frameIntervalUs),
          intervalUs_(limits.bitrate.frameIntervalUs) {
        up.shape.loss = 0;
        up.shape.bitsPerSecond = 1'000 * MBPS;
        viewer.parityKernel = fastestGfKernel().multiplyAdd;
        viewer.matchesSentFrame = [this](const VideoHeader& frame,
                                         std::span<const uint8_t> actual) {
            const uint32_t expectedBytes = frameBytes_.at(frame.frame);
            if (actual.size() != expectedBytes) return false;
            if (frame.frame == cachedFrame_) {
                return std::equal(actual.begin(), actual.end(), cached_.begin());
            }
            fillPattern(verifyBuf_, expectedBytes, frame.frame);
            return std::equal(actual.begin(), actual.end(), verifyBuf_.begin());
        };
    }

    void run(uint64_t durationUs) {
        const uint64_t until = nowUs + durationUs;
        for (; nowUs < until; nowUs += STEP_US) {
            if (nowUs >= nextPictureUs_) {
                nextPictureUs_ += intervalUs_;
                if (picturesChange) {
                    fresh_ = true;
                    capturedUs_ = nowUs;
                }
            }
            askForFrame();
            if (nowUs >= nextIdleUs_) sendIdle();
            if (nowUs >= nextPongUs_) {
                nextPongUs_ = nowUs + 100'000;
                Bytes pong = down.takeBuffer(PONG_BYTES);
                encodePong({}, pong);
                down.send(nowUs, packet_++, std::move(pong));
            }
            while (auto arrived = down.arrivedBy(nowUs)) {
                viewer.onDatagram(arrived->arriveUs, arrived->number, arrived->inner);
                down.recycle(std::move(arrived->inner));
            }
            if (const auto report = viewer.tick(nowUs)) {
                Bytes inner = up.takeBuffer(REPORT_MAX_BYTES);
                inner.resize(encodeReport(*report, inner));
                up.send(nowUs, reportNumber_++, std::move(inner));
                reports++;
            }
            while (auto arrived = up.arrivedBy(nowUs)) {
                onReport(*arrived);
                up.recycle(std::move(arrived->inner));
            }
        }
    }

    uint32_t keyframesAfter(uint64_t us) const {
        return static_cast<uint32_t>(std::count_if(keyframesUs.begin(), keyframesUs.end(),
                                                   [us](uint64_t t) { return t > us; }));
    }

    // How long after it was sent the frame could be decoded.
    uint64_t latencyUs(uint32_t frame) const {
        const auto at = viewer.decodedAtUs(frame);
        return at ? *at - sentUs.at(frame) : UINT64_MAX;
    }

    uint64_t nowUs = 1'000;
    bool picturesChange = true;
    enum class Made : uint8_t { Frame, LeftOut, Empty };
    std::function<Made(const FrameOrder&)> encode; // nothing: a frame each time
    double keyframeCost = 3.0;                     // a keyframe's bytes against an average frame's
    size_t datagramLimit = MEDIA_DATAGRAM_START_BYTES;
    FrameSchedule schedule;
    SendController& controller;
    SimulatedPath down;
    SimulatedPath up;
    ViewerModel viewer;

    uint32_t framesSent = 0;
    uint32_t newestChange = 0; // the frame that shows the last picture that was new
    uint32_t repeats = 0;
    uint32_t newAsAgain = 0; // new pictures the encoder was told to spend next to nothing on
    uint32_t idles = 0;
    uint32_t largestTarget = 0; // asked of the encoder for anything but a keyframe
    uint32_t reports = 0;
    uint32_t repairOrders = 0;
    uint32_t parityPeak = 0;
    std::map<uint32_t, int> repairsOf;
    std::map<uint32_t, uint64_t> sentUs;
    std::map<uint32_t, uint32_t> repairFrames; // frame -> the older one it predicts from
    std::vector<uint64_t> keyframesUs;
    std::vector<Cut> cuts;

  private:
    static void fillPattern(Bytes& out, size_t length, uint32_t seed) {
        out.resize(length);
        for (size_t i = 0; i < length; i++) {
            out[i] = static_cast<uint8_t>((i * 131 + (i >> 8U) * 17 + seed) & 0xFFU);
        }
    }

    void sendShard(const SentFlight& flight, uint32_t shard, uint8_t extraFlags) {
        if (cachedFrame_ != flight.frame) {
            cachedFrame_ = flight.frame;
            fillPattern(cached_, frameBytes_.at(flight.frame), flight.frame);
        }
        const Bytes& content = cached_;
        const ShardPlan& plan = flight.plan;
        const size_t payloadBytes = plan.bytesOf(shard);
        Bytes inner = down.takeBuffer(VIDEO_HEADER_BYTES + payloadBytes);
        VideoHeader header;
        header.flags =
            static_cast<uint8_t>((flight.refFrame == 0 ? VIDEO_FLAG_KEYFRAME : 0U) | extraFlags);
        header.frame = flight.frame;
        header.refFrame = flight.refFrame;
        header.frameBytes = plan.frameBytes;
        header.dataShards = static_cast<uint16_t>(plan.dataShards);
        header.parityShards = static_cast<uint16_t>(flight.parityShards);
        header.shard = static_cast<uint16_t>(shard);
        header.sendTimeUs = static_cast<uint32_t>(nowUs & UINT32_MAX);
        encodeVideoHeader(header, inner);
        const std::span<uint8_t> payload(inner.data() + VIDEO_HEADER_BYTES, payloadBytes);
        if (shard < plan.dataShards) {
            std::copy_n(content.begin() + plan.offsetOf(shard), payloadBytes, payload.begin());
        } else {
            const std::array<std::span<uint8_t>, 1> row{payload};
            EXPECT(writeParityRows(plan, plan.blockOf(shard), plan.rowOf(shard), content, row,
                                   fastestGfKernel().multiplyAdd));
        }
        down.send(nowUs, packet_++, std::move(inner));
    }

  public:
    static ReportWatch watchFrom(uint64_t us, uint64_t roundTripUs) {
        ReportWatch watch;
        watch.start(us, static_cast<uint32_t>(roundTripUs));
        return watch;
    }

  private:
    void askForFrame() {
        const FrameSchedule::Due due =
            schedule.due(static_cast<uint32_t>(datagramLimit), false, nowUs);
        EXPECT(!due.askAgainUs || *due.askAgainUs > nowUs); // or its owner would spin
        const FrameOrder& order = due.order;
        if (order.kind == FrameKind::Skip) {
            orderedFrame_ = 0;
            return;
        }
        if (orderedFrame_ != order.frame) {
            orderedFrame_ = order.frame;
            orderedUs_ = nowUs;
        }
        // Everything but the usual frame is made at once, from the picture there is.
        if (capturedUs_ == 0 || (order.kind == FrameKind::Predicted && !fresh_)) return;
        unshown_ = unshown_ || fresh_;
        fresh_ = false;
        const Made made = encode ? encode(order) : Made::Frame;
        if (made == Made::Frame) return sendFrame(order);
        orderedFrame_ = 0;
        if (made == Made::LeftOut) {
            schedule.onFrameLeftOut(nowUs);
        } else {
            controller.onFrameRefused(SendController::Refused::Empty, nowUs);
        }
    }

    void sendFrame(const FrameOrder& order) {
        const bool keyframe = order.kind == FrameKind::Keyframe;
        const double cost = keyframe ? keyframeCost : 1.0;
        const auto bytes = static_cast<uint32_t>(order.targetBytes * cost);
        SentFlight flight;
        flight.frame = order.frame;
        flight.refFrame = order.refFrame;
        flight.plan = planFrame(bytes, order.shardLimit);
        flight.parityShards = controller.parityShards(flight.plan, nowUs);
        flight.firstSendUs = nowUs;
        flight.lastPacketNumber = packet_ + flight.plan.dataShards + flight.parityShards - 1;
        frameBytes_[order.frame] = bytes;
        const bool changed = std::exchange(unshown_, false);
        schedule.onFrameSent(flight, changed, orderedUs_, capturedUs_);
        if (order.kind == FrameKind::Again) (changed ? newAsAgain : repeats)++;
        if (changed) newestChange = order.frame;
        if (!keyframe) largestTarget = std::max(largestTarget, order.targetBytes);
        EXPECT(flight.parityShards <= std::max(flight.plan.dataShards, 2 * flight.plan.blocks));
        parityPeak = std::max(parityPeak, flight.parityShards / flight.plan.blocks);
        framesSent++;
        sentUs[order.frame] = nowUs;
        if (keyframe) keyframesUs.push_back(nowUs);
        if (order.kind == FrameKind::Repair) repairFrames[order.frame] = order.refFrame;
        const uint32_t shards = flight.plan.dataShards + flight.parityShards;
        for (uint32_t shard = 0; shard < shards; shard++) sendShard(flight, shard, 0);
        nextIdleUs_ = nowUs + intervalUs_;
    }

    void sendIdle() {
        Bytes inner = down.takeBuffer(IDLE_BYTES);
        encodeIdle({IDLE_STATE_UNCHANGED, framesSent, static_cast<uint32_t>(nowUs & UINT32_MAX)},
                   inner);
        down.send(nowUs, packet_++, std::move(inner));
        nextIdleUs_ = nowUs + 100'000;
        idles++;
    }

    void onReport(const InFlight& arrived) {
        const auto report = need(decodeReport(arrived.inner));
        const uint64_t before = controller.bitsPerSecond();
        const auto repair = schedule.onReport(report, arrived.number, nowUs);
        if (controller.bitsPerSecond() < before) {
            cuts.push_back({nowUs, before, controller.bitsPerSecond()});
        }
        if (!repair) return;
        repairOrders++;
        repairsOf[repair->flight.frame]++;
        for (uint32_t b = 0; b < repair->flight.plan.blocks; b++) {
            const ParityRun& run = repair->blocks[b];
            for (uint32_t r = 0; r < run.count; r++) {
                const uint32_t shard = repair->flight.plan.parityShardAt(b, run.firstRow + r);
                EXPECT(shard >= repair->flight.plan.dataShards + repair->flight.parityShards);
                sendShard(repair->flight, shard, VIDEO_FLAG_REPAIR);
            }
        }
    }

    uint64_t intervalUs_;
    uint64_t nextPictureUs_ = 1'000;
    uint64_t nextIdleUs_ = 1'000;
    uint64_t capturedUs_ = 0;
    uint64_t orderedUs_ = 0;
    uint32_t orderedFrame_ = 0;
    bool fresh_ = false;   // a picture the encoder has not had
    bool unshown_ = false; // one it had and no frame shows yet
    uint64_t nextPongUs_ = 0;
    uint64_t packet_ = 0;
    uint64_t reportNumber_ = 0;
    std::map<uint32_t, uint32_t> frameBytes_;
    uint32_t cachedFrame_ = 0;
    Bytes cached_;
    Bytes verifyBuf_;
};

void testSteadyPath() {
    TEST("a clean path: one keyframe, no cut, every frame, and the rate climbs to its limit");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    Simulation sim(limitsAt(60, 25 * MBPS), shape);
    sim.run(20 * SECOND_US);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
    EXPECT(sim.cuts.empty());
    EXPECT_EQ(sim.repairOrders, 0U);
    EXPECT(sim.viewer.decodedCount() + 1 >= sim.framesSent);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
    EXPECT(sim.controller.capacityBps().has_value());
    const uint64_t capacity = need(sim.controller.capacityBps());
    EXPECT(capacity > 57 * MBPS && capacity < 63 * MBPS);
    // 60% of the path, reached at a few percent a second.
    EXPECT(sim.controller.bitsPerSecond() > 33 * MBPS);
    EXPECT(sim.controller.bitsPerSecond() <= capacity * 60 / 100);
    const uint32_t roundTripUs = need(sim.controller.roundTripUs());
    EXPECT(roundTripUs >= 2'000 && roundTripUs < 14'000);

    TEST("the climb takes a few percent a second, and stops at the cap");
    Simulation slow(limitsAt(60, 25 * MBPS), PathShape{});
    slow.run(5 * SECOND_US);
    const uint64_t after = slow.controller.bitsPerSecond();
    EXPECT(after > 28 * MBPS && after < 32 * MBPS);
    SendLimits capped = limitsAt(60, 25 * MBPS);
    capped.bitrate.capBps = 26 * MBPS;
    Simulation atCap(capped, PathShape{});
    atCap.run(5 * SECOND_US);
    EXPECT_EQ(atCap.controller.bitsPerSecond(), 26 * MBPS);
}

void testCapacityHalves() {
    TEST("capacity halves: cut within a few frames, and the queue goes away");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    Simulation sim(limitsAt(60, 34 * MBPS), shape);
    sim.run(3 * SECOND_US);
    EXPECT(sim.cuts.empty());
    const uint64_t changedUs = sim.nowUs;
    sim.down.shape.bitsPerSecond = 30 * MBPS;
    sim.run(4 * SECOND_US);
    EXPECT(!sim.cuts.empty());
    if (!sim.cuts.empty()) {
        std::printf("  first cut %llu us after the change, rate now %llu, cuts %zu\n",
                    static_cast<unsigned long long>(sim.cuts.front().atUs - changedUs),
                    static_cast<unsigned long long>(sim.controller.bitsPerSecond()),
                    sim.cuts.size());
        EXPECT(sim.cuts.front().atUs - changedUs < 200'000);
        EXPECT(sim.cuts.front().after <= sim.cuts.front().before * 85 / 100);
    }
    EXPECT(sim.controller.bitsPerSecond() < 28 * MBPS);
    EXPECT(sim.controller.bitsPerSecond() > 12 * MBPS);
    const uint32_t newest = sim.viewer.newestDecoded();
    EXPECT(sim.latencyUs(newest) < 30'000);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});

    TEST("what an overflowing queue drops is answered by the rate, not by parity");
    shape.queueLimitUs = 25'000;
    Simulation shallow(limitsAt(60, 34 * MBPS), shape);
    shallow.run(2 * SECOND_US);
    shallow.down.shape.bitsPerSecond = 15 * MBPS;
    // The first losses come before the round trip shows the queue; then parity settles.
    shallow.run(500'000);
    shallow.parityPeak = 0;
    shallow.run(3 * SECOND_US);
    std::printf("  overflow: parity peak %u, cuts %zu\n", shallow.parityPeak, shallow.cuts.size());
    EXPECT(!shallow.cuts.empty());
    EXPECT(shallow.parityPeak <= 8);
    EXPECT(shallow.latencyUs(shallow.viewer.newestDecoded()) < 40'000);

    TEST("cuts are at least a round trip and a frame apart");
    for (size_t i = 1; i < sim.cuts.size(); i++) {
        EXPECT(sim.cuts[i].atUs - sim.cuts[i - 1].atUs >= 16'666 + 2'000);
    }
}

void testRadioGap() {
    TEST("a single 30 ms gap cuts nothing, at any phase and frame rate");
    for (const uint32_t fps : {30U, 60U, 120U}) {
        for (uint64_t phase = 0; phase < 16; phase += 3) {
            PathShape shape;
            shape.bitsPerSecond = 60 * MBPS;
            Simulation sim(limitsAt(fps, 30 * MBPS), shape);
            sim.run(2 * SECOND_US);
            const uint64_t from = sim.nowUs + phase * 1'000;
            sim.down.holdBetween(from, from + 30'000);
            sim.run(SECOND_US);
            EXPECT(sim.cuts.empty());
            EXPECT(sim.viewer.decodedCount() + 1 >= sim.framesSent);
            EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
        }
    }
}

void testSlowLeak() {
    TEST("a delay that leaks upwards is found and cut before it is a frame long");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    Simulation sim(limitsAt(60, 34 * MBPS), shape);
    sim.run(2 * SECOND_US);
    // About 3% less than the flights need: half a millisecond more for each frame.
    const uint64_t rate = sim.controller.bitsPerSecond();
    sim.down.shape.bitsPerSecond = rate * 97 / 100;
    const uint64_t changedUs = sim.nowUs;
    uint64_t worst = 0;
    uint32_t seen = sim.framesSent;
    sim.run(3 * SECOND_US);
    for (const uint32_t last = sim.viewer.newestDecoded(); seen < last; seen++) {
        worst = std::max(worst, sim.latencyUs(seen));
    }
    EXPECT(!sim.cuts.empty());
    if (!sim.cuts.empty()) {
        std::printf("  first cut %llu ms after the change, worst frame %llu us\n",
                    static_cast<unsigned long long>((sim.cuts.front().atUs - changedUs) / 1000),
                    static_cast<unsigned long long>(worst));
        EXPECT(sim.cuts.front().atUs - changedUs < SECOND_US);
    }
    EXPECT(worst < 45'000);
    EXPECT(sim.latencyUs(sim.viewer.newestDecoded()) < 25'000);
}

void testRandomLoss() {
    TEST("2% random loss: no cut, more parity, and the picture hardly notices");
    PathShape shape;
    shape.loss = 0.02;
    Simulation sim(limitsAt(60, 30 * MBPS), shape);
    EXPECT(!sim.controller.lossMeasured(sim.nowUs));
    sim.run(20 * SECOND_US);
    EXPECT(sim.cuts.empty());
    EXPECT(sim.parityPeak > 2);
    EXPECT(sim.controller.lossMeasured(sim.nowUs));
    EXPECT(sim.controller.lossRate(sim.nowUs) > 0.01);
    EXPECT(sim.controller.lossRate(sim.nowUs) < 0.035);
    std::printf("  frames %u, decoded %zu, repairs %u, keyframes %zu, parity peak %u\n",
                sim.framesSent, sim.viewer.decodedCount(), sim.repairOrders, sim.keyframesUs.size(),
                sim.parityPeak);
    EXPECT(sim.viewer.decodedCount() + 3 >= sim.framesSent);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
    EXPECT(sim.keyframesUs.size() <= 2);
    EXPECT(sim.controller.redundantSound(sim.nowUs));
}

void testBurstLoss() {
    TEST("bursts of 5: parity covers the longest run over the blocks");
    PathShape shape;
    shape.loss = 0.01;
    shape.lossBurst = 5;
    Simulation sim(limitsAt(60, 30 * MBPS), shape);
    sim.run(20 * SECOND_US);
    EXPECT(sim.cuts.empty());
    EXPECT(sim.parityPeak >= 5);
    std::printf("  frames %u, decoded %zu, repairs %u, keyframes %zu, parity peak %u\n",
                sim.framesSent, sim.viewer.decodedCount(), sim.repairOrders, sim.keyframesUs.size(),
                sim.parityPeak);
    EXPECT(sim.viewer.decodedCount() * 100 >= sim.framesSent * size_t{99});
    EXPECT(sim.keyframesUs.size() <= 4);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
}

void testReordering() {
    TEST("reordering is not loss: no cut, no lost frame");
    PathShape shape;
    shape.reorder = 0.05;
    Simulation sim(limitsAt(60, 30 * MBPS), shape);
    sim.run(10 * SECOND_US);
    EXPECT(sim.cuts.empty());
    // Measured, and none: not the same as nothing measured.
    EXPECT(sim.controller.lossMeasured(sim.nowUs));
    EXPECT(sim.controller.lossRate(sim.nowUs) < 0.005);
    EXPECT(!sim.controller.lossMeasured(sim.nowUs + 10 * SECOND_US));
    EXPECT(sim.viewer.decodedCount() + 1 >= sim.framesSent);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
}

// Everything the path carries in one frame's time is lost.
void loseFlights(Simulation& sim, uint32_t flights) {
    const double before = sim.down.shape.loss;
    sim.down.shape.loss = 1.0;
    sim.run(flights * 16'700ULL);
    sim.down.shape.loss = before;
}

void testFreshParity() {
    TEST("a short round trip: one repair with fresh rows, once per frame, and no keyframe");
    Simulation sim(limitsAt(60, 30 * MBPS), PathShape{});
    sim.run(SECOND_US);
    loseFlights(sim, 1);
    sim.run(SECOND_US);
    EXPECT(sim.repairOrders >= 1);
    for (const auto& [frame, times] : sim.repairsOf) EXPECT_EQ(times, 1);
    EXPECT(sim.viewer.repairShards > 0);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
    EXPECT(sim.repairFrames.empty());
    EXPECT(sim.viewer.decodedCount() + 1 >= sim.framesSent);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);

    TEST("a still picture's lost tail is found by IDLE and repaired the same way");
    Simulation still(limitsAt(60, 30 * MBPS), PathShape{});
    still.run(SECOND_US);
    loseFlights(still, 1);
    still.picturesChange = false;
    still.run(SECOND_US);
    EXPECT(still.repairOrders >= 1);
    EXPECT_EQ(still.viewer.newestDecoded(), still.framesSent);
}

void testChainRepair() {
    PathShape far;
    far.delayUs = 20'000;

    TEST("a long round trip: the next frame predicts from one the viewer decoded");
    SendLimits able = limitsAt(60, 30 * MBPS);
    able.maxReferenceDistance = 16;
    Simulation sim(able, far);
    sim.run(SECOND_US);
    loseFlights(sim, 1);
    sim.run(SECOND_US);
    EXPECT_EQ(sim.repairOrders, 0U);
    EXPECT_EQ(sim.repairFrames.size(), size_t{1});
    for (const auto& [frame, reference] : sim.repairFrames) {
        EXPECT(reference < frame - 1);
        EXPECT(sim.viewer.hasDecoded(reference));
        EXPECT(sim.viewer.hasDecoded(frame));
    }
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
    EXPECT(sim.viewer.newestDecoded() + 4 >= sim.framesSent);

    TEST("an encoder that cannot: one keyframe, not one for each report before it is seen");
    Simulation plain(limitsAt(60, 30 * MBPS), far);
    plain.run(SECOND_US);
    loseFlights(plain, 1);
    plain.run(SECOND_US);
    EXPECT_EQ(plain.keyframesUs.size(), size_t{2});
    EXPECT(plain.viewer.newestDecoded() + 4 >= plain.framesSent);

    TEST("keyframes are at least 250 ms apart whatever is lost, and the picture comes back");
    plain.down.shape.loss = 0.6;
    plain.run(3 * SECOND_US);
    plain.down.shape.loss = 0.0;
    plain.run(SECOND_US);
    EXPECT(plain.keyframesUs.size() > 3);
    for (size_t i = 1; i < plain.keyframesUs.size(); i++) {
        EXPECT(plain.keyframesUs[i] - plain.keyframesUs[i - 1] >= 250'000);
    }
    EXPECT(plain.viewer.newestDecoded() + 4 >= plain.framesSent);

    TEST("the repair frame itself lost: another one follows");
    Simulation twice(able, far);
    twice.run(SECOND_US);
    loseFlights(twice, 5);
    twice.run(SECOND_US);
    EXPECT(twice.viewer.newestDecoded() + 4 >= twice.framesSent);

    TEST("a decoder reset asks for a keyframe and gets one");
    Simulation reset(able, far);
    reset.run(SECOND_US);
    reset.viewer.loseDecoder();
    reset.run(SECOND_US);
    EXPECT_EQ(reset.keyframesUs.size(), size_t{2});
    EXPECT(reset.viewer.newestDecoded() + 4 >= reset.framesSent);
}

void testSkipAndTooLarge() {
    TEST("the first frame is a keyframe, and the next predicts from it");
    SendController controller(limitsAt(60, 30 * MBPS));
    const FrameOrder first = controller.nextFrame(1200, 1'000);
    EXPECT(first.kind == FrameKind::Keyframe);
    EXPECT_EQ(first.frame, 1U);
    SentFlight flight;
    flight.frame = 1;
    flight.plan = planFrame(first.targetBytes, first.shardLimit);
    flight.parityShards = 2;
    flight.firstSendUs = 1'000;
    controller.onFlightStarted(flight);
    const FrameOrder second = controller.nextFrame(1200, 33'000);
    EXPECT(second.kind == FrameKind::Predicted);
    EXPECT_EQ(second.frame, 2U);
    EXPECT_EQ(second.refFrame, 1U);

    TEST("a frame too large is not sent: a keyframe that aims at half follows, 250 ms after the "
         "last, and the limit for a frame stays");
    using Refused = SendController::Refused;
    const uint32_t limit = second.maxBytes;
    controller.onFrameRefused(Refused::TooLarge, 33'000);
    const FrameOrder early = controller.nextFrame(1200, 50'000);
    EXPECT(early.kind == FrameKind::Skip);
    EXPECT(early.notBeforeUs == uint64_t{251'000});
    const FrameOrder smaller = controller.nextFrame(1200, 251'000);
    EXPECT(smaller.kind == FrameKind::Keyframe);
    EXPECT_EQ(smaller.frame, 2U);
    EXPECT_EQ(smaller.maxBytes, limit);
    EXPECT(smaller.targetBytes <= second.targetBytes / 2);
    flight.frame = 2;
    flight.firstSendUs = 251'000;
    controller.onFlightStarted(flight);
    EXPECT_EQ(controller.nextFrame(1200, 270'000).targetBytes, second.targetBytes);

    TEST("an encoder that gives nothing sendable is asked later each time, and given up on");
    for (const Refused why : {Refused::TooLarge, Refused::Empty}) {
        SendController failing(limitsAt(60, 30 * MBPS));
        uint64_t nowUs = 1'000;
        std::vector<uint64_t> waits;
        while (!failing.encoderFailed()) {
            const FrameOrder order = failing.nextFrame(1200, nowUs);
            EXPECT(order.kind == FrameKind::Keyframe);
            EXPECT_EQ(order.maxBytes, limit);
            EXPECT(order.targetBytes == second.targetBytes || why == Refused::TooLarge);
            failing.onFrameRefused(why, nowUs);
            const auto next = need(failing.nextFrame(1200, nowUs).notBeforeUs);
            waits.push_back(next - nowUs);
            nowUs = next;
        }
        EXPECT((waits == std::vector<uint64_t>{16'666, 33'332, 66'664, 133'328, 250'000, 250'000,
                                               250'000, 250'000}));
    }

    TEST("one frame that can be sent ends the count");
    SendController recovers(limitsAt(60, 30 * MBPS));
    for (int i = 0; i < 20; i++) {
        for (int bad = 0; bad < 7; bad++) recovers.onFrameRefused(Refused::TooLarge, 1'000);
        flight.frame = static_cast<uint32_t>(i + 1);
        recovers.onFlightStarted(flight);
    }
    EXPECT(!recovers.encoderFailed());

    TEST("a viewer that comes back starts at a keyframe");
    controller.restart();
    EXPECT(controller.nextFrame(1200, 9'000'000).kind == FrameKind::Keyframe);

    TEST("a probed path gives larger shards");
    EXPECT_EQ(controller.nextFrame(1472, 9'000'000).shardLimit, SHARD_LIMIT_PROBED);
    EXPECT_EQ(controller.nextFrame(1200, 9'000'000).shardLimit, SHARD_LIMIT_START);
}

void testLargeDatagramsVanish() {
    TEST("large datagrams that vanish while small ones arrive are told apart from loss");
    PathShape shape;
    shape.loss = 0.02;
    Simulation sim(limitsAt(60, 30 * MBPS), shape);
    sim.datagramLimit = MEDIA_DATAGRAM_MAX_BYTES;
    bool ever = false;
    for (int i = 0; i < 100; i++) {
        sim.run(50'000);
        ever = ever || sim.controller.largeDatagramsVanish();
    }
    EXPECT(!ever);
    sim.down.shape.largestDatagram = 1400;
    sim.run(400'000);
    EXPECT(sim.controller.largeDatagramsVanish());
    sim.datagramLimit = MEDIA_DATAGRAM_START_BYTES;
    sim.run(SECOND_US);
    EXPECT(!sim.controller.largeDatagramsVanish());
    EXPECT(sim.viewer.newestDecoded() + 4 >= sim.framesSent);
}

void testWirelessReports() {
    TEST("a report for every fourth frame carries the same decisions");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    Simulation sim(limitsAt(60, 34 * MBPS), shape, 4);
    sim.run(2 * SECOND_US);
    EXPECT(sim.reports < 40);
    EXPECT(sim.cuts.empty());
    const uint64_t changedUs = sim.nowUs;
    sim.down.shape.bitsPerSecond = 30 * MBPS;
    sim.run(3 * SECOND_US);
    EXPECT(!sim.cuts.empty());
    if (!sim.cuts.empty()) EXPECT(sim.cuts.front().atUs - changedUs < 300'000);
    EXPECT(sim.latencyUs(sim.viewer.newestDecoded()) < 30'000);
}

void testParityNumbers() {
    TEST("parity per block: at least 2, the run over the blocks, more with loss, at most the data "
         "or 2");
    EXPECT_EQ(parityPerBlock({0.0, 0}, 1, 36), 2U);
    EXPECT_EQ(parityPerBlock({0.0, 5}, 1, 36), 5U);
    EXPECT_EQ(parityPerBlock({0.0, 7}, 3, 88), 3U);
    EXPECT_EQ(parityPerBlock({0.02, 0}, 1, 36), 4U);
    EXPECT(parityPerBlock({0.05, 0}, 1, 100) > parityPerBlock({0.02, 0}, 1, 100));
    EXPECT_EQ(parityPerBlock({0.5, 900}, 1, 10), 10U);
    EXPECT_EQ(parityPerBlock({0.0, 0}, 1, 1), 2U);
    EXPECT_EQ(parityPerBlock({0.5, 900}, 1, 1), 2U);
    EXPECT_EQ(parityPerBlock({0.5, 900}, 1, 3), 3U);
    EXPECT_EQ(parityShardsFor(planFrame(400, SHARD_LIMIT_START), {0.0, 0}), 2U);
    const ShardPlan plan = planFrame(300000, SHARD_LIMIT_START);
    EXPECT_EQ(parityShardsFor(plan, {0.0, 0}), 6U);
    EXPECT_EQ(parityShardsFor({}, {0.0, 0}), 0U);

    TEST("the frame budget leaves room for the flight's parity and headers");
    for (const uint64_t bps : {2 * MBPS, 30 * MBPS, 150 * MBPS}) {
        for (const ParityNeeds needs :
             {ParityNeeds{}, ParityNeeds{0.02, 5}, ParityNeeds{0.2, 60}}) {
            const uint32_t bytes = frameBudgetBytes(bps, 16'666, SHARD_LIMIT_START, needs);
            const ShardPlan p = planFrame(bytes, SHARD_LIMIT_START);
            const uint64_t flight =
                uint64_t{p.dataShards + parityShardsFor(p, needs)} * MEDIA_DATAGRAM_START_BYTES;
            const uint64_t allowed = bps * 16'666 / SECOND_US / 8;
            EXPECT(flight <= allowed + 2 * MEDIA_DATAGRAM_START_BYTES);
            EXPECT(flight + 4 * MEDIA_DATAGRAM_START_BYTES >= allowed);
        }
    }
}

void testEstimators() {
    TEST("the baseline is the smallest delay of the last 10 s, and forgets older ones");
    WindowedMinimum minimum;
    EXPECT(!minimum.value(0).has_value());
    minimum.add(-50, 0);
    minimum.add(100, 5 * SECOND_US);
    EXPECT(minimum.value(9 * SECOND_US) == int64_t{-50});
    EXPECT(minimum.value(11 * SECOND_US) == int64_t{100});
    EXPECT(!minimum.value(60 * SECOND_US).has_value());

    TEST("capacity is a low percentile: one optimistic sample moves nothing");
    CapacityEstimate capacity;
    EXPECT(!capacity.bitsPerSecond().has_value());
    for (int i = 0; i < 15; i++) capacity.add(50 * MBPS);
    capacity.add(900 * MBPS);
    EXPECT(capacity.bitsPerSecond() == 50 * MBPS);
    for (int i = 0; i < 4; i++) capacity.add(20 * MBPS);
    EXPECT(capacity.bitsPerSecond() == 20 * MBPS);

    TEST("round trip: across the 32-bit wrap, and never from a saturated hold");
    PathEstimator path;
    ReportMessage report;
    report.receivedPackets = 1;
    report.echoSendTimeUs = 0xFFFFFF00U;
    report.holdUs = 500;
    path.onReport(report, 0x100000000ULL + 1'000);
    EXPECT(path.roundTripUs() == uint32_t{1'000 + 256 - 500});
    PathEstimator held;
    report.holdUs = UINT16_MAX;
    held.onReport(report, 0x100000000ULL + 100'000);
    EXPECT(!held.roundTripUs().has_value());

    TEST("loss between two reports: the counts wrap, and a miscount measures nothing");
    PathEstimator counts;
    report.holdUs = 0;
    report.highestPacket = 0xFFFFFFF0U;
    report.receivedPackets = 0xFFFFFF00U;
    EXPECT(!counts.onReport(report, 1).has_value());
    report.highestPacket = 0x10;
    report.receivedPackets = 0xFFFFFF1CU;
    const auto sample = need(counts.onReport(report, 2));
    EXPECT_EQ(sample.expected, 32U);
    EXPECT_EQ(sample.lost, 4);
    report.receivedPackets = 5;
    report.highestPacket = 0x1;
    EXPECT(!counts.onReport(report, 3).has_value());
}

void testBitrateEvidence() {
    const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
    const std::optional<uint64_t> capacity = 100 * MBPS;
    // One frame an interval, timed the moment it is sent.
    const auto after = [&](std::initializer_list<FrameEvidence> frames) {
        BitrateController bitrate(limits);
        uint64_t sendUs = 0;
        for (FrameEvidence evidence : frames) {
            evidence.sendUs = sendUs += limits.frameIntervalUs;
            bitrate.onFrame(evidence, capacity, 2'000, sendUs);
        }
        return bitrate;
    };

    TEST("loss alone and a small queue alone cut nothing; loss with a rising queue cuts at once");
    EXPECT(after({{0, 0, false}, {0, 0, true}}).bitsPerSecond() >= 30 * MBPS);
    EXPECT(after({{0, 0, false}, {0, 6'000, false}}).bitsPerSecond() >= 30 * MBPS);
    EXPECT(after({{0, 0, false}, {0, 6'000, true}}).bitsPerSecond() < 26 * MBPS);
    EXPECT(after({{0, 6'000, false}, {0, 5'900, true}}).bitsPerSecond() >= 30 * MBPS);

    TEST("a queue stops the climb before it is evidence for a cut");
    const BitrateController late = after({{0, 0, false}, {0, 9'000, false}});
    EXPECT_EQ(late.bitsPerSecond(), 30 * MBPS);
    const uint64_t soon = uint64_t{2} * limits.frameIntervalUs;
    EXPECT(late.congested(soon));
    EXPECT(!after({{0, 0, false}, {0, 1'000, false}}).congested(soon));

    TEST("two late frames in a row cut to the lower of 85% and 90% of the capacity");
    EXPECT_EQ(after({{0, 9'000, false}, {0, 9'000, false}}).bitsPerSecond(), 30 * MBPS * 85 / 100);
    BitrateController narrow(limits);
    narrow.onFrame({10, 9'000, false}, 20 * MBPS, 2'000, 10);
    narrow.onFrame({16'676, 9'500, false}, 20 * MBPS, 2'000, 16'676);
    EXPECT_EQ(narrow.bitsPerSecond(), 18 * MBPS);

    TEST("a cut never goes below the floor");
    BitrateController floor(limits);
    for (uint64_t i = 1; i < 200; i++) {
        floor.onFrame({i * 16'666, 50'000, false}, 1 * MBPS, 2'000, i * 16'666);
    }
    EXPECT_EQ(floor.bitsPerSecond(), 2 * MBPS);

    TEST("a repaired frame's span is no sample of the capacity");
    PathEstimator path;
    const FrameTiming timing{1, 5'000, 4'000, 30};
    path.onFrameTiming(timing, {1'000, 30, 1'200, true}, 6'000);
    EXPECT(!path.capacityBps().has_value());
    path.onFrameTiming({2, 5'000, 4'000, 7}, {1'000, 30, 1'200, false}, 6'000);
    EXPECT(!path.capacityBps().has_value());
    path.onFrameTiming(timing, {1'000, 30, 1'200, false}, 6'000);
    EXPECT(path.capacityBps() == 69'600'000ULL);
}

void testCapacityBoundsTheRate() {
    const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
    const auto after = [&](std::initializer_list<uint64_t> samples, uint64_t capacityBps) {
        BitrateController bitrate(limits);
        uint64_t nowUs = 0;
        for (const uint64_t sample : samples) {
            nowUs += limits.frameIntervalUs;
            FrameEvidence evidence;
            evidence.sendUs = nowUs;
            evidence.capacitySampleBps = sample;
            bitrate.onFrame(evidence, capacityBps, 2'000, nowUs);
        }
        return bitrate.bitsPerSecond();
    };
    TEST("a capacity under the rate for more than one sample cuts to 90% of it, with no delay");
    EXPECT_EQ(after({20 * MBPS}, 20 * MBPS), 30 * MBPS);
    EXPECT_EQ(after({20 * MBPS, 20 * MBPS}, 20 * MBPS), 18 * MBPS);
    EXPECT_EQ(after({29 * MBPS, 29 * MBPS}, 29 * MBPS), 29 * MBPS * 90 / 100);
    EXPECT_EQ(after({20 * MBPS, 90 * MBPS, 20 * MBPS}, 20 * MBPS), 30 * MBPS);
    EXPECT_EQ(after({20 * MBPS, 20 * MBPS}, 40 * MBPS), 30 * MBPS);

    TEST(
        "a buffer of one frame and a path just under the rate: no delay shows, and the rate falls");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    shape.queueLimitUs = 15'700;
    Simulation sim(limitsAt(60, 34 * MBPS), shape);
    sim.run(2 * SECOND_US);
    EXPECT(sim.cuts.empty());
    sim.down.shape.bitsPerSecond = 33 * MBPS;
    sim.run(500'000);
    std::printf("  one-frame buffer: rate %llu\n",
                static_cast<unsigned long long>(sim.controller.bitsPerSecond()));
    EXPECT(sim.controller.bitsPerSecond() < 30 * MBPS);
}

void testShallowBuffer() {
    TEST("a keyframe that never arrives is asked for again at half the size, until one does");
    PathShape small;
    small.bitsPerSecond = 60 * MBPS;
    small.queueLimitUs = 8'333;
    Simulation first(limitsAt(60, 30 * MBPS), small);
    first.run(2 * SECOND_US);
    EXPECT(first.viewer.newestDecoded() + 4 >= first.framesSent);
    EXPECT(first.keyframesUs.size() <= 3);

    TEST("half an interval of buffer and half the capacity: under it within half a second");
    PathShape shape;
    shape.bitsPerSecond = 60 * MBPS;
    shape.queueLimitUs = 8'333;
    Simulation sim(limitsAt(60, 34 * MBPS), shape);
    sim.run(500'000);
    EXPECT(sim.controller.bitsPerSecond() > 30 * MBPS);
    sim.down.shape.bitsPerSecond = 30 * MBPS;
    sim.run(500'000);
    std::printf("  shallow buffer: rate %llu after 0.5 s\n",
                static_cast<unsigned long long>(sim.controller.bitsPerSecond()));
    for (int i = 0; i < 50; i++) {
        EXPECT(sim.controller.bitsPerSecond() < 30 * MBPS);
        sim.run(100'000);
    }
    EXPECT(sim.viewer.newestDecoded() + 4 >= sim.framesSent);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
}

void testLossThatStays() {
    TEST("15% loss with no delay: a cut each second while it lasts, and none within the first");
    PathShape shape;
    shape.loss = 0.15;
    Simulation sim(limitsAt(60, 30 * MBPS), shape);
    sim.run(900'000);
    EXPECT(sim.cuts.empty());
    sim.run(4'600'000);
    EXPECT(sim.cuts.size() >= 4 && sim.cuts.size() <= 5);
    for (size_t i = 0; i < sim.cuts.size(); i++) {
        // The climb of the frame the same report timed is in the rate after the cut.
        EXPECT(sim.cuts[i].after >= sim.cuts[i].before * 85 / 100);
        EXPECT(sim.cuts[i].after < sim.cuts[i].before * 86 / 100);
        if (i > 0) EXPECT(sim.cuts[i].atUs - sim.cuts[i - 1].atUs >= SECOND_US);
    }

    TEST("3% random loss on an ample path never lowers the rate");
    shape.loss = 0.03;
    Simulation ample(limitsAt(60, 30 * MBPS), shape);
    ample.run(20 * SECOND_US);
    EXPECT(ample.cuts.empty());
    EXPECT(ample.controller.bitsPerSecond() >= 30 * MBPS);

    TEST("two flights lost whole in a radio gap cut nothing");
    Simulation gap(limitsAt(60, 30 * MBPS), PathShape{});
    gap.run(2 * SECOND_US);
    gap.down.shape.loss = 1.0;
    gap.run(30'000);
    gap.down.shape.loss = 0.0;
    gap.run(2 * SECOND_US);
    EXPECT(gap.cuts.empty());
}

void testLateReportsOfAKeyframe() {
    TEST("reports that have not seen the keyframe ask for no second one, however long the path");
    PathShape veryFar;
    veryFar.delayUs = 200'000;
    Simulation sim(limitsAt(60, 30 * MBPS), veryFar);
    sim.run(2 * SECOND_US);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
    sim.viewer.loseDecoder();
    sim.run(2 * SECOND_US);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{2});
}

void testKeyframeLostBeforeAStillPicture() {
    TEST("the whole keyframe has passed and the gap is still open: it was lost, though no frame "
         "came after it to show it");
    SendController controller(limitsAt(60, 30 * MBPS));
    uint64_t packet = 0;
    const auto send = [&](uint32_t frame, uint32_t refFrame, uint64_t atUs) {
        SentFlight flight;
        flight.frame = frame;
        flight.refFrame = refFrame;
        flight.plan = planFrame(8'000, SHARD_LIMIT_START);
        flight.parityShards = 2;
        flight.firstSendUs = atUs;
        packet += flight.plan.dataShards + flight.parityShards;
        flight.lastPacketNumber = packet;
        controller.onFlightStarted(flight);
    };
    send(1, 0, 1'000);
    send(2, 1, 17'000);
    ReportMessage report;
    report.gap = true;
    report.gapFrame = 2;
    report.ackFrame = 1;
    report.highestFrame = 2;
    report.highestPacket = static_cast<uint32_t>(packet);
    report.receivedPackets = 9;
    report.holdUs = REPORT_FIELD_SATURATED;
    controller.onReport(report, 0, 270'000);
    EXPECT(controller.nextFrame(1200, 270'000).kind == FrameKind::Keyframe);
    send(3, 0, 270'000);
    report.highestFrame = 3;
    report.highestPacket = static_cast<uint32_t>(packet - 1);
    controller.onReport(report, 1, 520'000);
    EXPECT(controller.nextFrame(1200, 520'000).kind == FrameKind::Predicted);
    report.highestPacket = static_cast<uint32_t>(packet);
    controller.onReport(report, 2, 521'000);
    EXPECT(controller.nextFrame(1200, 521'000).kind == FrameKind::Keyframe);
}

void testFramesLeftOut() {
    using Made = Simulation::Made;
    const SendLimits limits = limitsAt(60, 20 * MBPS);
    TEST("an encoder that leaves every second frame out: every other picture, and one keyframe");
    Simulation half(limits, PathShape{});
    half.encode = [left = false](const FrameOrder&) mutable {
        left = !left;
        return left ? Made::LeftOut : Made::Frame;
    };
    half.run(10 * SECOND_US);
    EXPECT_TELLING(half.framesSent >= 290, half.framesSent << " frames in 10 s");
    EXPECT_EQ(half.keyframesUs.size(), size_t{1});
    EXPECT(!half.controller.encoderFailed());

    TEST("the last change left out before the screen stands is shown, however often it was");
    for (const int times : {1, 3, 10}) {
        Simulation still(limits, PathShape{});
        still.run(SECOND_US);
        still.picturesChange = false; // the viewer has all there was
        still.run(200'000);
        still.picturesChange = true;
        const uint32_t before = still.framesSent;
        int left = times;
        still.encode = [&left](const FrameOrder&) {
            return left-- > 0 ? Made::LeftOut : Made::Frame;
        };
        still.run(17'000);
        still.picturesChange = false;
        still.run(SECOND_US);
        EXPECT(left < 0);
        EXPECT(still.newestChange > before);
        EXPECT(still.viewer.newestDecoded() >= still.newestChange);
        EXPECT_EQ(still.keyframesUs.size(), size_t{1});
    }

    TEST("a keyframe left out is asked for again a frame's time later, not at once");
    FrameSchedule schedule(limits, 0, Simulation::watchFrom(0, 2'000));
    EXPECT(schedule.due(1200, false, 1'000).order.kind == FrameKind::Keyframe);
    schedule.onFrameLeftOut(2'000);
    const FrameSchedule::Due wait = schedule.due(1200, false, 2'000);
    EXPECT(wait.order.kind == FrameKind::Skip);
    EXPECT(wait.askAgainUs == uint64_t{2'000 + 16'666});
    EXPECT(schedule.due(1200, false, 18'666).order.kind == FrameKind::Keyframe);

    TEST("one that leaves everything out has failed after 2 s, and not before");
    Simulation none(limits, PathShape{});
    none.run(SECOND_US);
    none.encode = [](const FrameOrder&) { return Made::LeftOut; };
    none.run(1'900'000);
    EXPECT(!none.controller.encoderFailed());
    none.run(200'000);
    EXPECT(none.controller.encoderFailed());
}

void testEmptyOutputsBetweenFrames() {
    using Made = Simulation::Made;
    const SendLimits limits = limitsAt(60, 20 * MBPS);
    TEST("an encoder that gives nothing every second time has failed within 2 s");
    Simulation half(limits, PathShape{});
    half.run(SECOND_US);
    half.encode = [empty = false](const FrameOrder&) mutable {
        empty = !empty;
        return empty ? Made::Empty : Made::Frame;
    };
    half.run(2 * SECOND_US);
    EXPECT(half.controller.encoderFailed());

    TEST("one that gave nothing while it warmed up has not");
    Simulation cold(limits, PathShape{});
    cold.encode = [n = 0](const FrameOrder&) mutable {
        return ++n <= 7 ? Made::Empty : Made::Frame;
    };
    cold.run(5 * SECOND_US);
    EXPECT(!cold.controller.encoderFailed());
    EXPECT(cold.framesSent > 200);

    TEST("one that gives nothing now and then has not");
    Simulation rare(limits, PathShape{});
    rare.encode = [n = 0](const FrameOrder&) mutable {
        return ++n % 4 == 0 ? Made::Empty : Made::Frame;
    };
    rare.run(20 * SECOND_US);
    EXPECT(!rare.controller.encoderFailed());
    EXPECT(rare.framesSent > 100);
}

void testLossAfterCongestion() {
    TEST("random loss after a moment of congestion is met with parity, and the picture goes on");
    PathShape shape;
    shape.bitsPerSecond = 150 * MBPS;
    shape.delayUs = 10'000; // too far for fresh parity within a frame
    Simulation sim(limitsAt(60, 50 * MBPS), shape);
    sim.run(2 * SECOND_US);
    sim.down.shape.bitsPerSecond = 40 * MBPS;
    sim.run(50'000);
    sim.down.shape.loss = 0.15;
    sim.run(50'000);
    sim.down.shape.bitsPerSecond = 150 * MBPS;
    sim.run(SECOND_US);
    const uint32_t from = sim.viewer.newestDecoded();
    const uint32_t sent = sim.framesSent;
    sim.run(2 * SECOND_US);
    std::printf("  loss after congestion: %u frames late after 1 s, %u of %u in 2 s more\n",
                sent - from, sim.viewer.newestDecoded() - from, sim.framesSent - sent);
    EXPECT(sent - from <= 30);
    EXPECT((sim.viewer.newestDecoded() - from) * 10 >= (sim.framesSent - sent) * 9);
    EXPECT(sim.controller.lossRate(sim.nowUs) > 0.1);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);

    TEST("congestion ends by itself when nothing completes to show that it did");
    BitrateController bitrate({16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS});
    bitrate.onUntimedLoss(40'000, std::nullopt, 20'000, SECOND_US);
    EXPECT(bitrate.congested(SECOND_US));
    EXPECT(bitrate.congested(SECOND_US + 249'999));
    EXPECT(!bitrate.congested(SECOND_US + 250'000));
}

void testSaturatedFields() {
    TEST("a span at the field's end lowers the estimate of the path and never raises it");
    // 60 datagrams of 1,200 bytes in at least 65,535 us: at most 8.6 Mbit/s.
    const FlightTiming flight{1'000, 60, 1'200, false};
    const FrameTiming saturated{1, 5'000, UINT16_MAX, 60};
    PathEstimator path;
    const auto first = path.onFrameTiming(saturated, flight, 6'000);
    EXPECT(first.capacityAtMost);
    EXPECT(!path.capacityBps()); // "at most" is no estimate to climb by
    for (uint32_t i = 0; i < 16; i++) path.onFrameTiming({2, 5'000, 9'440, 60}, flight, 6'000);
    EXPECT(path.capacityBps() == 60 * MBPS);
    for (uint32_t i = 0; i < 4; i++) path.onFrameTiming(saturated, flight, 6'000);
    EXPECT(need(path.capacityBps()) < 9 * MBPS);
    PathEstimator slow;
    for (uint32_t i = 0; i < 16; i++) {
        slow.onFrameTiming({2, 5'000, 60'000, 8}, {1'000, 8, 1'200, false}, 6'000);
    }
    const uint64_t before = need(slow.capacityBps());
    for (uint32_t i = 0; i < 16; i++) slow.onFrameTiming(saturated, flight, 6'000);
    EXPECT(slow.capacityBps() == before);

    TEST("a rate over what a saturated span allows is cut to it, and one under it climbs nothing");
    const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
    const auto after = [&](uint64_t atMost) {
        BitrateController bitrate(limits);
        for (uint64_t i = 1; i <= 2; i++) {
            bitrate.onFrame({i * 16'666, 0, false, atMost, true}, std::nullopt, 2'000, i * 16'666);
        }
        return bitrate.bitsPerSecond();
    };
    EXPECT_EQ(after(10 * MBPS), 9 * MBPS);
    EXPECT_EQ(after(140 * MBPS), 30 * MBPS);
}

void testNoReportsNoFrames() {
    SendLimits able = limitsAt(60, 30 * MBPS);
    able.maxReferenceDistance = 64;

    TEST("reports stop in full flow: no frame is ordered 250 ms and a round trip later");
    Simulation sim(able, PathShape{});
    sim.run(2 * SECOND_US);
    const uint64_t stoppedUs = sim.nowUs;
    sim.up.shape.loss = 1.0;
    sim.run(SECOND_US);
    EXPECT(sim.sentUs.rbegin()->second <= stoppedUs + 250'000 + 20'000);
    EXPECT(sim.sentUs.rbegin()->second >= stoppedUs + 200'000);
    const uint32_t idles = sim.idles;
    sim.run(SECOND_US);
    EXPECT(sim.idles >= idles + 9); // as for a still picture

    TEST("the next report starts them again, from a frame it says was decoded");
    const uint32_t newest = sim.framesSent;
    const size_t keyframes = sim.keyframesUs.size();
    sim.up.shape.loss = 0.0;
    sim.run(500'000);
    EXPECT(sim.framesSent > newest + 20);
    EXPECT_EQ(sim.keyframesUs.size(), keyframes);
    EXPECT_EQ(sim.viewer.wrongFrames, 0U);
    EXPECT(sim.viewer.newestDecoded() + 4 >= sim.framesSent);

    TEST("frames lost on the way into the silence: the first after it names the one decoded");
    sim.up.shape.loss = 1.0;
    sim.run(100'000);
    sim.down.shape.loss = 1.0;
    sim.run(900'000);
    sim.repairFrames.clear();
    sim.up.shape.loss = 0.0;
    sim.down.shape.loss = 0.0;
    const uint32_t decoded = sim.viewer.newestDecoded();
    sim.run(500'000);
    EXPECT_EQ(sim.repairFrames.size(), size_t{1});
    for (const auto& [frame, from] : sim.repairFrames) EXPECT_EQ(from, decoded);
    EXPECT_EQ(sim.keyframesUs.size(), keyframes);

    TEST("and an encoder that cannot go back so far gives a keyframe");
    Simulation plain(limitsAt(60, 30 * MBPS), PathShape{});
    plain.run(SECOND_US);
    plain.up.shape.loss = 1.0;
    plain.run(100'000);
    plain.down.shape.loss = 1.0;
    plain.run(900'000);
    plain.up.shape.loss = 0.0;
    plain.down.shape.loss = 0.0;
    plain.run(500'000);
    EXPECT_EQ(plain.keyframesUs.size(), size_t{2});
    EXPECT(plain.viewer.newestDecoded() + 4 >= plain.framesSent);

    TEST("a viewer that never reports is sent frames for 250 ms and no more");
    Simulation mute(limitsAt(60, 30 * MBPS), PathShape{});
    mute.up.shape.loss = 1.0;
    mute.run(5 * SECOND_US);
    // Eight as they come, and the rest 50 ms apart: its decoder has shown nothing.
    EXPECT_TELLING(mute.framesSent >= 10 && mute.framesSent <= 12, mute.framesSent << " frames");
}

// Bytes asked of the encoder for one frame at the stream's rate.
constexpr uint32_t budgetAt(uint64_t bps) {
    return static_cast<uint32_t>(bps * 16'666 / SECOND_US / 8);
}

void testViewerBehind() {
    TEST("a decoder slower than the stream: two frames wait at most once the host has learned");
    PathShape shape;
    shape.bitsPerSecond = 200 * MBPS;
    SendLimits limits = limitsAt(60, 20 * MBPS);
    limits.bitrate.capBps = 20 * MBPS;
    Simulation sim(limits, shape);
    sim.viewer.decodeUs = 25'000;
    sim.run(3 * SECOND_US);
    const size_t learned = sim.viewer.left().size();
    sim.viewer.mostWaitingAsOneLeft = 0;
    sim.run(20 * SECOND_US);
    const uint32_t waiting = sim.viewer.mostWaitingAsOneLeft;
    EXPECT(waiting <= 2);
    EXPECT_EQ(sim.keyframesUs.size(), size_t{1});
    EXPECT(sim.repairFrames.empty());

    TEST("and its pictures leave evenly, near the rate it can do");
    const auto& left = sim.viewer.left();
    uint64_t longest = 0;
    for (size_t i = learned + 1; i < left.size(); i++) {
        longest = std::max(longest, left[i].second - left[i - 1].second);
    }
    const size_t pictures = left.size() - learned;
    std::printf("  slow decoder: %zu pictures in 20 s, longest gap %llu us, most waiting %u\n",
                pictures, static_cast<unsigned long long>(longest), waiting);
    EXPECT(pictures >= size_t{20} * 33); // of 40 a second at the very most
    EXPECT(longest <= 60'000);

    TEST("reports that are lost while it says BEHIND do not make it seem slower than it is");
    for (const uint64_t silentUs : {50'000U, 100'000U, 200'000U, 400'000U, 800'000U}) {
        for (uint64_t phase = 0; phase < 4; phase++) {
            Simulation cut(limits, shape);
            cut.viewer.decodeUs = 20'000;
            cut.run(3 * SECOND_US);
            for (int look = 0; look < 50'000 && !cut.viewer.behind(); look++) cut.run(200);
            cut.run(1'000 + phase * 2'000);
            cut.up.shape.loss = 1.0;
            cut.run(silentUs);
            cut.up.shape.loss = 0.0;
            cut.run(SECOND_US);
            const size_t before = cut.viewer.left().size();
            cut.run(3 * SECOND_US);
            const size_t shown = cut.viewer.left().size() - before;
            EXPECT_TELLING(shown >= size_t{3} * 40, shown << " pictures in 3 s after " << silentUs
                                                          << " us without a report");
        }
    }

    TEST("a picture that moves is not taken for a still one because its frames are far apart");
    for (const uint64_t decodeUs : {25'000U, 40'000U, 90'000U}) {
        Simulation moving(limits, shape);
        moving.viewer.decodeUs = decodeUs;
        moving.run(10 * SECOND_US);
        EXPECT_TELLING(moving.newAsAgain == 0, moving.newAsAgain << " of " << moving.framesSent);
        moving.picturesChange = false;
        moving.run(2 * SECOND_US);
        EXPECT(moving.viewer.newestLeft() >= moving.newestChange);
    }

    TEST("frames that are fewer are not larger");
    EXPECT(sim.largestTarget > 0 && sim.largestTarget <= budgetAt(20 * MBPS));
    sim.largestTarget = 0;
    sim.run(5 * SECOND_US);
    EXPECT(sim.largestTarget > 0 && sim.largestTarget <= budgetAt(20 * MBPS));

    TEST("a viewer that is fast again is back at the stream's rate");
    sim.viewer.decodeUs = 3'000;
    sim.run(33 * SECOND_US); // the longest wait there is
    EXPECT_EQ(sim.schedule.pace().intervalUs(), 16'666U);
    sim.run(5 * SECOND_US);
    EXPECT(!sim.schedule.pace().slowed());
    const uint32_t before = sim.framesSent;
    sim.run(SECOND_US);
    EXPECT(sim.framesSent - before >= 59);

    TEST("a decoder slow for one second: at the stream's rate about a second after it");
    Simulation moment(limits, shape);
    moment.viewer.decodeUs = 3'000;
    moment.run(3 * SECOND_US);
    moment.viewer.decodeUs = 30'000;
    moment.run(SECOND_US);
    EXPECT(moment.schedule.pace().slowed());
    moment.viewer.decodeUs = 3'000;
    moment.run(SECOND_US + 200'000);
    EXPECT_EQ(moment.schedule.pace().intervalUs(), 16'666U);
    const uint32_t from = moment.framesSent;
    moment.run(SECOND_US);
    EXPECT(moment.framesSent - from >= 59);

    TEST("while the newest report says BEHIND: no frame, and a repair and NEED_KEYFRAME still go");
    Simulation held(limits, shape);
    held.run(SECOND_US);
    uint64_t number = 1'000'000;
    ReportMessage report;
    report.ackFrame = held.framesSent;
    report.highestFrame = held.framesSent;
    report.receivedPackets = 1;
    report.highestPacket = 1'000'000;
    report.holdUs = REPORT_FIELD_SATURATED;
    report.behind = true;
    const auto due = [&] { return held.schedule.due(1200, false, held.nowUs).order.kind; };
    held.schedule.onReport(report, number++, held.nowUs);
    EXPECT(due() == FrameKind::Skip);
    ReportMessage gap = report;
    gap.gap = true;
    gap.gapFrame = held.framesSent;
    gap.ackFrame = held.framesSent - 1;
    EXPECT(held.schedule.onReport(gap, number++, held.nowUs).has_value());
    EXPECT(due() == FrameKind::Skip);
    report.needKeyframe = true;
    held.schedule.onReport(report, number++, held.nowUs);
    EXPECT(due() == FrameKind::Keyframe);
    report.needKeyframe = false;
    held.schedule.onReport(report, number++, held.nowUs);
    EXPECT(due() == FrameKind::Skip);
    report.behind = false;
    held.schedule.onReport(report, number++, held.nowUs);
    EXPECT(due() != FrameKind::Skip);

    TEST("a decoder that holds pictures back is found out and is not taken for a slow one");
    Simulation holds(limits, shape);
    holds.viewer.holdBack(2, false);
    holds.run(5 * SECOND_US);
    EXPECT_EQ(holds.schedule.pace().intervalUs(), 16'666U);
    EXPECT(!holds.viewer.behind());
    EXPECT(holds.viewer.newestDecoded() + 4 >= holds.framesSent);
}

// How long after `fromUs` the first picture left the decoder.
uint64_t firstPictureUs(const Simulation& sim, uint64_t fromUs) {
    for (const auto& [frame, atUs] : sim.viewer.left()) {
        if (atUs >= fromUs) return atUs - fromUs;
    }
    return UINT64_MAX;
}

void testDecoderStarts() {
    PathShape shape;
    shape.bitsPerSecond = 200 * MBPS;
    shape.delayUs = 5'000;
    const auto limitsOf = [](uint32_t fps) {
        SendLimits limits = limitsAt(fps, 20 * MBPS);
        limits.bitrate.capBps = 20 * MBPS;
        return limits;
    };
    for (const uint32_t fps : {60U, 120U}) {
        TEST("a decoder that takes 400 ms for its first picture finds no pile behind it");
        Simulation slow(limitsOf(fps), shape, 4);
        slow.viewer.startUs = 400'000;
        slow.run(2 * SECOND_US);
        EXPECT_TELLING(slow.viewer.mostInside <= 16,
                       slow.viewer.mostInside << " frames at " << fps << " a second");
        EXPECT(firstPictureUs(slow, 0) < 450'000);
        EXPECT_EQ(slow.newAsAgain, 0U);
        const uint32_t before = slow.framesSent;
        slow.run(SECOND_US);
        EXPECT(slow.framesSent - before >= fps - 1);

        TEST("one that holds many pictures back still returns its first within a second");
        Simulation holds(limitsOf(fps), shape, 4);
        holds.viewer.startUs = 60'000;
        holds.viewer.holdBack(16, false);
        holds.run(2 * SECOND_US);
        EXPECT(firstPictureUs(holds, 0) < SECOND_US);

        TEST("one that needs less than eight waits for nothing");
        Simulation few(limitsOf(fps), shape, 4);
        few.viewer.startUs = 60'000;
        few.viewer.holdBack(4, false);
        few.run(SECOND_US);
        const uint64_t fourLaterUs = 4 * SECOND_US / fps;
        EXPECT(firstPictureUs(few, 0) < std::max<uint64_t>(fourLaterUs, 75'000) + 20'000);

        TEST("a decoder that starts over in mid-stream gets the same start");
        slow.viewer.mostInside = 0;
        const uint64_t lostUs = slow.nowUs;
        slow.viewer.loseDecoder();
        slow.run(2 * SECOND_US);
        EXPECT_EQ(slow.keyframesUs.size(), size_t{2});
        EXPECT_TELLING(slow.viewer.mostInside <= 16,
                       slow.viewer.mostInside << " frames at " << fps << " a second");
        EXPECT(firstPictureUs(slow, lostUs + 100'000) < 700'000);
    }

    TEST("the ninth frame waits for 50 ms, until the first one left the decoder");
    const SendLimits limits = limitsOf(60);
    const auto start = [&limits](uint32_t frames) {
        FrameSchedule schedule(limits, 0, Simulation::watchFrom(0, 200'000));
        for (uint32_t frame = 1; frame <= frames; frame++) {
            SentFlight flight;
            flight.frame = frame;
            flight.refFrame = frame - 1;
            flight.plan = planFrame(8'000, SHARD_LIMIT_START);
            flight.firstSendUs = uint64_t{frame} * 16'666;
            flight.lastPacketNumber = uint64_t{frame} * 10;
            schedule.onFrameSent(flight, true, flight.firstSendUs, flight.firstSendUs);
        }
        return schedule;
    };
    ReportMessage report;
    report.receivedPackets = 1;
    report.highestFrame = 8;
    report.highestPacket = 80;
    report.holdUs = REPORT_FIELD_SATURATED;
    EXPECT(start(7).due(1200, false, 130'000).order.kind == FrameKind::Predicted);
    FrameSchedule eight = start(8);
    const uint64_t eighthUs = uint64_t{8} * 16'666;
    const FrameSchedule::Due held = eight.due(1200, false, eighthUs + 49'999);
    EXPECT(held.order.kind == FrameKind::Skip && held.askAgainUs == eighthUs + 50'000);
    EXPECT(eight.due(1200, false, eighthUs + 50'000).order.kind != FrameKind::Skip);
    report.ackFrame = 1;
    eight.onReport(report, 0, eighthUs + 10'000);
    EXPECT(eight.due(1200, false, eighthUs + 10'000).order.kind == FrameKind::Predicted);

    TEST("a keyframe that answers a loss starts nothing, one that was asked for does");
    for (const bool asked : {false, true}) {
        FrameSchedule schedule = start(8);
        report.ackFrame = 8;
        report.needKeyframe = asked;
        schedule.onReport(report, 0, 300'000);
        if (!asked) schedule.controller().restart();
        uint32_t frame = 9;
        const auto send = [&](uint32_t refFrame, uint64_t atUs) {
            SentFlight flight;
            flight.frame = frame;
            flight.refFrame = refFrame;
            flight.plan = planFrame(8'000, SHARD_LIMIT_START);
            flight.firstSendUs = atUs;
            flight.lastPacketNumber = uint64_t{frame} * 10;
            schedule.onFrameSent(flight, true, atUs, atUs);
            frame++;
        };
        EXPECT(schedule.due(1200, false, 300'000).order.kind == FrameKind::Keyframe);
        send(0, 300'000);
        for (uint64_t i = 1; i < 8; i++) send(frame - 1, 300'000 + i * 16'666);
        const uint64_t lastUs = 300'000 + uint64_t{7} * 16'666;
        EXPECT(schedule.due(1200, false, lastUs + 17'000).order.kind ==
               (asked ? FrameKind::Skip : FrameKind::Predicted));
        if (!asked) continue;

        TEST("a keyframe of a start that is lost and asked for again counts from the new one");
        report.highestPacket = (frame - 1) * 10;
        report.highestFrame = frame - 1;
        schedule.onReport(report, 1, 600'000);
        EXPECT(schedule.due(1200, false, 600'000).order.kind == FrameKind::Keyframe);
        send(0, 600'000);
        for (uint64_t i = 1; i < 7; i++) send(frame - 1, 600'000 + i * 16'666);
        EXPECT(schedule.due(1200, false, 717'000).order.kind == FrameKind::Predicted);
        send(frame - 1, 717'000);
        EXPECT(schedule.due(1200, false, 734'000).order.kind == FrameKind::Skip);
    }
}

void testStillPicture() {
    const auto stop = [](Simulation& sim) {
        sim.viewer.decodeUs = 0; // each picture leaves at once, unless it is held back
        sim.run(SECOND_US);
        sim.picturesChange = false;
        sim.repeats = 0;
        sim.run(2 * SECOND_US);
    };
    TEST("a picture that stops: no repeat where the report comes within a frame's time");
    Simulation cable(limitsAt(60, 30 * MBPS), PathShape{});
    stop(cable);
    EXPECT_EQ(cable.repeats, 0U);
    EXPECT_EQ(cable.viewer.newestLeft(), cable.framesSent);

    TEST("three at most over Wi-Fi, whose reports are for every fourth frame");
    PathShape wifi;
    wifi.delayUs = 3'000;
    uint32_t most = 0;
    for (uint64_t frames = 0; frames < 8; frames++) {
        Simulation air(limitsAt(60, 30 * MBPS), wifi, 4);
        air.run(frames * 16'666);
        stop(air);
        most = std::max(most, air.repeats);
        EXPECT(air.viewer.newestLeft() >= air.newestChange);
    }
    std::printf("  still over wifi: %u repeats at most\n", most);
    EXPECT(most >= 1 && most <= 3);

    TEST("a decoder that holds two back is given the frames it needs, and shows the last change");
    Simulation holds(limitsAt(60, 30 * MBPS), PathShape{});
    holds.viewer.holdBack(2, true);
    stop(holds);
    EXPECT_EQ(holds.repeats, 2U);
    EXPECT(holds.viewer.newestLeft() >= holds.newestChange);
    const uint32_t idles = holds.idles;
    holds.run(SECOND_US);
    EXPECT(holds.idles >= idles + 9);
    EXPECT_EQ(holds.repeats, 2U);

    TEST("a viewer that never acknowledges is sent sixteen and then IDLE; a change starts again");
    Simulation deaf(limitsAt(60, 30 * MBPS), PathShape{});
    deaf.viewer.decodes = false;
    stop(deaf);
    EXPECT_EQ(deaf.repeats, 16U);
    deaf.picturesChange = true;
    deaf.run(16'700);
    deaf.picturesChange = false;
    deaf.run(2 * SECOND_US);
    EXPECT_EQ(deaf.repeats, 32U);

    TEST("a picture that comes late is repeated, and the one after it has sixteen of its own");
    Simulation late(limitsAt(60, 30 * MBPS), PathShape{});
    late.run(SECOND_US);
    late.viewer.decodes = false;
    late.run(50'000);
    late.picturesChange = false;
    late.run(100'000);
    const uint32_t whileLate = late.repeats;
    EXPECT(whileLate >= 3 && whileLate < 16);
    late.picturesChange = true;
    late.run(16'700);
    late.picturesChange = false;
    late.run(2 * SECOND_US);
    EXPECT_EQ(late.repeats, whileLate + 16);

    TEST("a decoder that starts over in front of a still picture shows it, however often");
    for (const uint32_t keeps : {1U, 2U, 3U}) {
        Simulation again(limitsAt(60, 30 * MBPS), PathShape{});
        again.viewer.holdBack(keeps, true);
        stop(again);
        for (int time = 1; time <= 20; time++) {
            const uint32_t before = again.framesSent;
            again.viewer.loseDecoder();
            again.run(SECOND_US);
            EXPECT_TELLING(again.viewer.newestLeft() > before, "a decoder that keeps "
                                                                   << keeps << " shows nothing the "
                                                                   << time << ". time");
        }
    }

    TEST("the last change, its repeats and the keyframe that answers all lost: another one comes");
    Simulation lost(limitsAt(60, 30 * MBPS), PathShape{});
    lost.run(SECOND_US);
    lost.down.shape.loss = 1.0;
    lost.run(50'000);
    lost.picturesChange = false;
    lost.run(400'000);
    lost.down.shape.loss = 0.0;
    const size_t keyframes = lost.keyframesUs.size();
    for (int i = 0; i < 1'000 && lost.keyframesUs.size() == keyframes; i++) lost.run(1'000);
    EXPECT_EQ(lost.keyframesUs.size(), keyframes + 1);
    lost.down.dropAll();
    lost.down.shape.loss = 1.0;
    lost.run(20'000);
    lost.down.shape.loss = 0.0;
    lost.run(800'000);
    EXPECT(lost.viewer.newestLeft() >= lost.newestChange);

    TEST("no repeat once reports have stopped");
    Simulation cut(limitsAt(60, 30 * MBPS), PathShape{});
    cut.viewer.decodes = false;
    cut.run(SECOND_US);
    cut.up.shape.loss = 1.0;
    cut.run(245'000);
    cut.picturesChange = false;
    cut.run(2 * SECOND_US);
    EXPECT(cut.repeats <= 1);

    TEST("no repeat while the viewer is behind");
    Simulation behind(limitsAt(60, 30 * MBPS), PathShape{});
    behind.viewer.decodes = false;
    behind.run(SECOND_US);
    behind.picturesChange = false;
    ReportMessage report;
    report.behind = true;
    report.receivedPackets = 1;
    report.holdUs = REPORT_FIELD_SATURATED;
    behind.schedule.onReport(report, 1'000'000, behind.nowUs);
    behind.run(200'000);
    EXPECT_EQ(behind.repeats, 0U);
    report.behind = false;
    behind.schedule.onReport(report, 1'000'001, behind.nowUs);
    behind.run(200'000);
    EXPECT(behind.repeats > 0);
}

void testHostileReports() {
    TEST("reports no viewer would write change no memory they do not own");
    satellite::test::SplitMix64 random{0xBADBEEF};
    Simulation sim(limitsAt(60, 30 * MBPS), PathShape{});
    sim.run(200'000);
    uint64_t number = 1'000'000;
    for (uint64_t i = 0; i < 20000; i++) {
        ReportMessage report;
        const auto pick = [&random](uint32_t near) {
            return random() % 3 == 0 ? static_cast<uint32_t>(random())
                                     : near + uint32_t(random() % 5);
        };
        report.gap = random() % 2 == 0;
        report.needKeyframe = random() % 4 == 0;
        report.timingCount = static_cast<uint8_t>(random() % 5);
        report.neededCount = report.gap ? static_cast<uint8_t>(random() % 33) : uint8_t{0};
        report.ackFrame = pick(10);
        report.highestFrame = pick(10);
        report.highestPacket = pick(400);
        report.receivedPackets = pick(400);
        report.echoSendTimeUs = pick(200'000);
        report.maxLossRun = static_cast<uint16_t>(random());
        report.gapFrame = pick(9);
        for (FrameTiming& t : report.timing) {
            t = {pick(8), pick(1'000), static_cast<uint16_t>(random()),
                 static_cast<uint16_t>(random())};
        }
        for (uint8_t& n : report.needed) n = static_cast<uint8_t>(random());
        const auto order = sim.controller.onReport(report, number++, sim.nowUs + i * 100);
        if (order) {
            for (uint32_t b = 0; b < order->flight.plan.blocks; b++) {
                EXPECT(order->blocks[b].firstRow + order->blocks[b].count <=
                       order->flight.plan.blockParityRows(b));
            }
        }
        const uint64_t bps = sim.controller.bitsPerSecond();
        EXPECT(bps >= 2 * MBPS && bps <= 150 * MBPS);
        EXPECT(sim.controller.nextFrame(1200, sim.nowUs + i * 100).targetBytes <= MAX_FRAME_BYTES);
    }

    TEST("a report that arrives after a newer one says nothing");
    SendController fresh(limitsAt(60, 30 * MBPS));
    ReportMessage newer;
    newer.receivedPackets = 1;
    newer.echoSendTimeUs = 5'000;
    fresh.onReport(newer, 5, 6'000);
    EXPECT(fresh.roundTripUs() == 1'000U);
    fresh.onReport(newer, 4, 900'000);
    EXPECT(fresh.roundTripUs() == 1'000U);

    TEST("nor does the first one, of its round trip, when it has nothing to echo");
    SendController first(limitsAt(60, 30 * MBPS));
    ReportMessage empty;
    empty.receivedPackets = 1;
    empty.holdUs = UINT16_MAX;
    first.onReport(empty, 1, 900'000);
    EXPECT(!first.roundTripUs().has_value());
}

void testGuardedCoreRules() {
    const auto makeFlight = [](uint32_t frame, uint32_t ref, uint64_t atUs, uint64_t lastPkt,
                               uint32_t shardLimit = SHARD_LIMIT_START) {
        SentFlight f;
        f.frame = frame;
        f.refFrame = ref;
        f.plan = planFrame(8'000, shardLimit);
        f.parityShards = 2;
        f.firstSendUs = atUs;
        f.lastPacketNumber = lastPkt;
        return f;
    };

    TEST("after a silence, the first report without GAP calls resume and repairs or sends a "
         "keyframe");
    {
        SendLimits limits = limitsAt(60, 20 * MBPS);
        limits.maxReferenceDistance = 4;
        FrameSchedule sched(limits, 0, Simulation::watchFrom(0, 2'000));
        sched.onFrameSent(makeFlight(1, 0, 1'000, 10), true, 1'000, 1'000);
        sched.onFrameSent(makeFlight(2, 1, 17'000, 20), true, 17'000, 17'000);
        sched.onFrameSent(makeFlight(3, 2, 34'000, 30), true, 34'000, 34'000);
        // Silence > 250 ms + RTT: reports stop.
        EXPECT(sched.due(1200, false, 400'000).order.kind == FrameKind::Skip);
        // First report after silence has NO GAP, but ackFrame is 1 (< lastFrame 3).
        ReportMessage r;
        r.receivedPackets = 10;
        r.highestFrame = 1;
        r.highestPacket = 10;
        r.ackFrame = 1;
        r.holdUs = REPORT_FIELD_SATURATED;
        sched.onReport(r, 1, 400'000);
        const FrameOrder next = sched.due(1200, false, 400'000).order;
        EXPECT(next.kind == FrameKind::Repair);
        EXPECT_EQ(next.refFrame, 1U);
    }

    TEST("after a silence with maxReferenceDistance 1, nothing is predicted before keyframe "
         "spacing");
    {
        SendLimits limits = limitsAt(60, 20 * MBPS);
        limits.maxReferenceDistance = 1;
        SendController ctrl(limits);
        ctrl.onFlightStarted(makeFlight(1, 0, 100'000, 10));
        ctrl.onFlightStarted(makeFlight(2, 1, 117'000, 20));
        ctrl.onFlightStarted(makeFlight(3, 2, 134'000, 30));
        ctrl.resume();
        ReportMessage r;
        r.receivedPackets = 10;
        r.highestFrame = 1;
        r.highestPacket = 10;
        r.ackFrame = 1;
        r.holdUs = REPORT_FIELD_SATURATED;
        ctrl.onReport(r, 1, 200'000);
        // Inside 250 ms of keyframe at 100 ms: must Skip until 350 ms, NOT predict from lost 3.
        const FrameOrder early = ctrl.nextFrame(1200, 200'000);
        EXPECT(early.kind == FrameKind::Skip);
        EXPECT(early.notBeforeUs == uint64_t{350'000});
        EXPECT(ctrl.nextFrame(1200, 350'000).kind == FrameKind::Keyframe);
    }

    TEST("an ackFrame that was never sent is not believed");
    {
        SendController ctrl(limitsAt(60, 20 * MBPS));
        ctrl.onFlightStarted(makeFlight(1, 0, 1'000, 10));
        ReportMessage r;
        r.receivedPackets = 10;
        r.highestFrame = 1;
        r.highestPacket = 10;
        r.ackFrame = 1;
        r.holdUs = REPORT_FIELD_SATURATED;
        ctrl.onReport(r, 1, 20'000);
        EXPECT_EQ(ctrl.ackFrame(), 1U);
        r.ackFrame = 6; // never sent
        ctrl.onReport(r, 2, 40'000);
        EXPECT_EQ(ctrl.ackFrame(), 1U);
    }

    TEST("large datagrams vanish only when small ones still arrive");
    {
        SendController ctrl(limitsAt(60, 20 * MBPS));
        uint64_t pkt = 0;
        for (uint32_t f = 1; f <= 4; f++) {
            pkt += 10;
            ctrl.onFlightStarted(
                makeFlight(f, f == 1 ? 0 : f - 1, f * 16'666ULL, pkt, SHARD_LIMIT_PROBED));
        }
        ReportMessage base;
        base.receivedPackets = 1;
        base.highestPacket = 1;
        base.holdUs = REPORT_FIELD_SATURATED;
        ctrl.onReport(base, 1, 100'000);
        // Everything lost (0 new received packets): largeLost == largeExpected -> NOT vanish!
        ReportMessage allLost = base;
        allLost.highestPacket = static_cast<uint32_t>(pkt);
        ctrl.onReport(allLost, 2, 120'000);
        EXPECT(!ctrl.largeDatagramsVanish());
        // Now one small datagram arrives while >50% lost -> largeDatagramsVanish turns true.
        ReportMessage oneSmall = allLost;
        oneSmall.highestPacket = static_cast<uint32_t>(pkt + 1);
        oneSmall.receivedPackets = 2;
        ctrl.onReport(oneSmall, 3, 140'000);
        EXPECT(ctrl.largeDatagramsVanish());
    }

    TEST("one outage is not loss that stays");
    {
        const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
        BitrateController bc(limits);
        // 2 spans of 100% loss at low rate (300 ms outage) + 6 clean spans: 25% total over 1 s,
        // NOT present in every eighth -> no cut.
        uint64_t t = 0;
        bc.onLoss({10, 0, 1200}, 2'000, t);
        for (int i = 0; i < 8; i++) {
            t += 130'000;
            const int32_t lost = i < 2 ? 10 : 0;
            bc.onLoss({10, lost, 1200}, 2'000, t);
        }
        EXPECT_EQ(bc.bitsPerSecond(), 30 * MBPS);
    }

    TEST("overflow loss cut holds only when sending near the full rate");
    {
        const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
        BitrateController bc(limits);
        // 40% loss across 2 spans while sending only ~1 Mbit/s (nearly still picture) -> no cut.
        bc.onLoss({10, 4, 1200}, 2'000, 0);
        bc.onLoss({10, 4, 1200}, 2'000, 130'000);
        bc.onLoss({10, 4, 1200}, 2'000, 260'000);
        EXPECT_EQ(bc.bitsPerSecond(), 30 * MBPS);
    }

    TEST("time without frames is not climbed for: 60 s still climbs by at most 0.1 s");
    {
        const BitrateLimits limits{16'666, 30 * MBPS, 2 * MBPS, 150 * MBPS};
        BitrateController bc(limits);
        bc.onFrame({1'000, 0, false, 100 * MBPS, false, false, 2'000}, 100 * MBPS, 2'000, 1'000);
        const uint64_t before = bc.bitsPerSecond();
        bc.onFrame({60 * SECOND_US, 0, false, 100 * MBPS, false, false, 2'000}, 100 * MBPS, 2'000,
                   60 * SECOND_US);
        const uint64_t gained = bc.bitsPerSecond() - before;
        // 4%/s * 0.1 s = 0.4% of 30 Mbit/s = 120 kbit/s (NOT 60 s = 72 Mbit/s).
        EXPECT(gained > 0 && gained <= 200'000);
    }

    TEST("only the last four frames are repaired; a gap five frames back yields no REPAIR");
    {
        SendLimits limits = limitsAt(60, 20 * MBPS);
        limits.maxReferenceDistance = 1;
        SendController ctrl(limits);
        uint64_t pkt = 0;
        for (uint32_t f = 1; f <= 6; f++) {
            pkt += 10;
            ctrl.onFlightStarted(makeFlight(f, f == 1 ? 0 : f - 1, f * 16'666ULL, pkt));
        }
        ReportMessage r;
        r.receivedPackets = static_cast<uint32_t>(pkt - 2);
        r.highestFrame = 6;
        r.highestPacket = static_cast<uint32_t>(pkt);
        r.ackFrame = 1;
        r.echoSendTimeUs = 6 * 16'666;
        r.holdUs = 0;
        r.gap = true;
        r.gapFrame = 2; // 6 - 2 == 4 >= REPAIRABLE_FRAMES (4)
        r.neededCount = 1;
        r.needed[0] = 1;
        const auto order = ctrl.onReport(r, 1, 6 * 16'666 + 2'000);
        EXPECT(!order.has_value());
        EXPECT(ctrl.nextFrame(1200, 400'000).kind == FrameKind::Keyframe);
    }

    TEST("a round trip over 5 s is ignored and leaves the estimate unchanged");
    {
        PathEstimator path;
        ReportMessage old;
        old.receivedPackets = 1;
        old.echoSendTimeUs = 1'000;
        old.holdUs = 0;
        path.onReport(old, 6'001'001); // 6.000001 s > 5 s
        EXPECT(!path.roundTripUs().has_value());
        old.echoSendTimeUs = 6'000'000;
        path.onReport(old, 6'005'000); // 5 ms
        EXPECT(path.roundTripUs() == 5'000U);
        old.echoSendTimeUs = 1'000;
        path.onReport(old, 6'002'000); // 6.001 s -> ignored
        EXPECT(path.roundTripUs() == 5'000U);
    }

    TEST("a stale slowRun does not cut on small frames without a capacity sample as the path "
         "widens");
    {
        BitrateController bitrate({16'666, 6 * MBPS, 2 * MBPS, 150 * MBPS});
        // Two slow 5 Mbit/s samples set slowRun_ >= 2 and cut to 4.5 Mbit/s.
        uint64_t t = SECOND_US;
        for (int i = 0; i < 3; i++) {
            t += 16'666;
            bitrate.onFrame({t, 0, false, 5 * MBPS, false, false, 15'000}, 5 * MBPS, 2'000, t);
        }
        EXPECT(bitrate.bitsPerSecond() < 5 * MBPS);
        // Now the path widens, but frames are small (<8 datagrams: no capacity sample, fast
        // flightUs = 500 us) while the percentile capacity estimate still reads 5 Mbit/s.
        for (int i = 0; i < 420; i++) {
            t += 16'666;
            bitrate.onFrame({t, 0, false, std::nullopt, false, false, 500}, 5 * MBPS, 2'000, t);
        }
        EXPECT_TELLING(bitrate.bitsPerSecond() > 6 * MBPS,
                       "stuck at " << bitrate.bitsPerSecond() / 1e6 << " Mbit/s");
        // Fast short flights cleared slowRun_, so one later slow sample alone does not cut.
        const uint64_t beforeOne = bitrate.bitsPerSecond();
        t += 16'666;
        bitrate.onFrame({t, 0, false, 5 * MBPS, false, false, 15'000}, 5 * MBPS, 2'000, t);
        EXPECT(bitrate.bitsPerSecond() >= beforeOne);
    }

    TEST("LIVE-SAT-5: paceBurstDatagrams doubles to 32 at >= 80 Mbps");
    EXPECT_EQ(SendController::paceBurstDatagrams(0ULL), 16U);
    EXPECT_EQ(SendController::paceBurstDatagrams(79'999'999ULL), 16U);
    EXPECT_EQ(SendController::paceBurstDatagrams(80'000'000ULL), 32U);
    EXPECT_EQ(SendController::paceBurstDatagrams(250'000'000ULL), 32U);
}

// To stderr, which holds nothing back: when a limit kills the run, the log of a machine
// nobody can reach still names the case it was in.
void step(const char* name, void (*run)()) {
    satellite::io::stderrWritten(std::fprintf(stderr, "  %s\n", name));
    satellite::io::written(stderr, std::fflush(stderr));
    const auto since = std::chrono::steady_clock::now();
    run();
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - since);
    satellite::io::stderrWritten(
        std::fprintf(stderr, "  %s took %lld ms\n", name, static_cast<long long>(took.count())));
    satellite::io::written(stderr, std::fflush(stderr));
}

} // namespace

int main() {
    return satellite::test::runMain("test_send_controller", [] {
        EXPECT(sodium_init() >= 0);
        std::printf("  gf kernel: %s\n", fastestGfKernel().name);
        step("testEstimators", testEstimators);
        step("testBitrateEvidence", testBitrateEvidence);
        step("testLateReportsOfAKeyframe", testLateReportsOfAKeyframe);
        step("testKeyframeLostBeforeAStillPicture", testKeyframeLostBeforeAStillPicture);
        step("testFramesLeftOut", testFramesLeftOut);
        step("testEmptyOutputsBetweenFrames", testEmptyOutputsBetweenFrames);
        step("testParityNumbers", testParityNumbers);
        step("testSteadyPath", testSteadyPath);
        step("testCapacityHalves", testCapacityHalves);
        step("testCapacityBoundsTheRate", testCapacityBoundsTheRate);
        step("testShallowBuffer", testShallowBuffer);
        step("testLossThatStays", testLossThatStays);
        step("testRadioGap", testRadioGap);
        step("testSlowLeak", testSlowLeak);
        step("testRandomLoss", testRandomLoss);
        step("testBurstLoss", testBurstLoss);
        step("testReordering", testReordering);
        step("testFreshParity", testFreshParity);
        step("testChainRepair", testChainRepair);
        step("testSkipAndTooLarge", testSkipAndTooLarge);
        step("testLargeDatagramsVanish", testLargeDatagramsVanish);
        step("testWirelessReports", testWirelessReports);
        step("testHostileReports", testHostileReports);
        step("testGuardedCoreRules", testGuardedCoreRules);
        step("testLossAfterCongestion", testLossAfterCongestion);
        step("testSaturatedFields", testSaturatedFields);
        step("testNoReportsNoFrames", testNoReportsNoFrames);
        step("testViewerBehind", testViewerBehind);
        step("testDecoderStarts", testDecoderStarts);
        step("testStillPicture", testStillPicture);
    });
}
