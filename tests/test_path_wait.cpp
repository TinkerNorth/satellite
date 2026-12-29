// SPDX-License-Identifier: LGPL-3.0-or-later

// M8 (PathWait + rate rules A/B/C/D) and M9 (multi-burst pacing of long flights):
// unit tests of PathWait and CapacityEstimate::peakBitsPerSecond, every row of the
// acceptance table, the five multi-stream/sound/crowd/lying/loss scenarios, and the
// 100 Mbit/s 128 KB switch simulation.
#include "core/screen/frame_parity.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/path_wait.h"
#include "core/screen/stream_params.h"
#include "screen_test_support.h"
#include "test_util.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

constexpr uint64_t MS = 1'000;
constexpr uint64_t SECOND = 1'000'000;
constexpr uint64_t MBPS = 1'000'000;
constexpr uint32_t IP_UDP_OVERHEAD = 28;

// ---- deterministic path + viewer model for M8/M9 scenarios ---------------------------

struct SimDatagram {
    enum class Kind : uint8_t { Shard, Idle, Sound, Report };
    Kind kind = Kind::Shard;
    uint32_t stream = 0;
    uint64_t number = 0;
    uint32_t bytes = 0;
    uint32_t sendTimeUs = 0;
    uint32_t frame = 0;
    uint32_t refFrame = 0;
    uint32_t shard = 0;
    ShardPlan plan;
    uint32_t newest = 0;
    ReportMessage report;
};

struct SimPathShape {
    uint64_t bps = 200 * MBPS;
    uint64_t delayUs = 2 * MS;
    uint64_t queueUs = 400 * MS;
    uint64_t queueBytes = 0; // 0: unlimited bytes (time limit only)
    double loss = 0.0;
    uint64_t busyEveryUs = 0;
    uint64_t busyLastsUs = 0;
    uint64_t lumpEveryUs = 0;
    uint32_t lumpBytes = 0;
};

class SharedPath {
  public:
    SharedPath(const SimPathShape& s, uint64_t seed) : shape(s), rng_{seed} {}

    SimPathShape shape;
    std::vector<std::pair<uint64_t, uint64_t>> holdWhile;
    std::function<uint64_t(uint64_t)> foreign;
    uint64_t droppedByQueue = 0;
    uint64_t carried = 0;

    void send(uint64_t nowUs, const SimDatagram& d) {
        drainSwitch(nowUs);
        const uint32_t wireBytes = d.bytes + IP_UDP_OVERHEAD;
        uint64_t heldTo = 0;
        for (const auto& [from, to] : holdWhile) {
            if (nowUs >= from && nowUs < to) heldTo = std::max(heldTo, to);
        }
        uint64_t busyTo = 0;
        if (shape.busyEveryUs > 0 && (nowUs % shape.busyEveryUs) < shape.busyLastsUs) {
            busyTo = nowUs - (nowUs % shape.busyEveryUs) + shape.busyLastsUs;
        }
        const uint64_t ext = foreign ? foreign(nowUs) : 0;
        uint64_t start = std::max({nowUs + ext, freeAtUs_, busyTo, heldTo});
        if (shape.lumpEveryUs > 0) {
            uint64_t from = std::max(start, lumpAtUs_);
            if (from >= lumpAtUs_ + shape.lumpEveryUs / 4 || lumpLeft_ < wireBytes) {
                lumpAtUs_ = std::max(lumpAtUs_ + shape.lumpEveryUs, from);
                lumpLeft_ = shape.lumpBytes;
                from = lumpAtUs_;
            }
            start = from;
        }
        if (start - nowUs > shape.queueUs) {
            droppedByQueue++;
            return;
        }
        if (shape.queueBytes > 0 && queuedBytes_ + wireBytes > shape.queueBytes) {
            droppedByQueue++;
            return;
        }
        serviceNs_ += uint64_t{wireBytes} * 8'000'000'000ULL / std::max<uint64_t>(shape.bps, 1);
        if (shape.lumpEveryUs > 0) lumpLeft_ -= wireBytes;
        freeAtUs_ = start + serviceNs_ / 1000;
        serviceNs_ %= 1000;
        if (shape.queueBytes > 0) {
            queuedBytes_ += wireBytes;
            inSwitch_.push_back({freeAtUs_, wireBytes});
        }
        if (shape.loss > 0.0 && unit() < shape.loss) return;
        carried++;
        const uint64_t arrive = std::max(freeAtUs_ + shape.delayUs, lastArriveUs_);
        lastArriveUs_ = arrive;
        const auto later = [](uint64_t at, const std::pair<uint64_t, SimDatagram>& e) {
            return at < e.first;
        };
        flying_.insert(std::upper_bound(flying_.begin(), flying_.end(), arrive, later),
                       {arrive, d});
    }

    std::optional<std::pair<uint64_t, SimDatagram>> arrived(uint64_t nowUs) {
        if (flying_.empty() || flying_.front().first > nowUs) return std::nullopt;
        auto out = flying_.front();
        flying_.pop_front();
        return out;
    }

    uint64_t peakSwitchBytes() const { return peakQueuedBytes_; }
    void resetPeakSwitchBytes() { peakQueuedBytes_ = queuedBytes_; }

  private:
    double unit() { return static_cast<double>(rng_() >> 11U) * 0x1.0p-53; }
    void drainSwitch(uint64_t nowUs) {
        while (!inSwitch_.empty() && inSwitch_.front().first <= nowUs) {
            queuedBytes_ -= inSwitch_.front().second;
            inSwitch_.pop_front();
        }
        peakQueuedBytes_ = std::max(peakQueuedBytes_, queuedBytes_);
    }

    satellite::test::SplitMix64 rng_;
    std::deque<std::pair<uint64_t, SimDatagram>> flying_;
    std::deque<std::pair<uint64_t, uint32_t>> inSwitch_;
    uint64_t queuedBytes_ = 0;
    uint64_t peakQueuedBytes_ = 0;
    uint64_t freeAtUs_ = 0;
    uint64_t lastArriveUs_ = 0;
    uint64_t serviceNs_ = 0;
    uint64_t lumpAtUs_ = 0;
    uint32_t lumpLeft_ = 0;
};

class SimViewer {
  public:
    SimViewer(uint32_t reportEvery, uint64_t frameIntervalUs)
        : reportEvery_(reportEvery), intervalUs_(frameIntervalUs) {}

    std::map<uint32_t, uint64_t> decodable;
    uint64_t longestWaitUs = 0;
    uint64_t longestSoundWaitUs = 0;
    uint32_t sounds = 0;
    uint64_t lastDatagramArriveUs = 0;

    void take(uint64_t nowUs, const SimDatagram& d) {
        lastDatagramArriveUs = nowUs;
        received_++;
        if (received_ == 1 || d.number > highestPacket_) {
            if (received_ > 1 && d.number > highestPacket_ + 1) {
                runs_.push_back({nowUs, d.number - highestPacket_ - 1});
            }
            highestPacket_ = d.number;
        }
        const uint32_t offset = clock(nowUs) - d.sendTimeUs;
        if (!zero_) zero_ = offset;
        const int64_t delay = clockDifference(offset, *zero_);
        quickest_.add(delay, nowUs);
        const auto late = static_cast<uint64_t>(
            std::max<int64_t>(delay - quickest_.value(nowUs).value_or(delay), 0));
        if (d.kind == SimDatagram::Kind::Sound) {
            sounds++;
            longestSoundWaitUs = std::max(longestSoundWaitUs, late);
        } else {
            longestWaitUs = std::max(longestWaitUs, late);
        }
        echoSend_ = d.sendTimeUs;
        echoAt_ = nowUs;
        hasEcho_ = true;
        if (late > std::max<uint64_t>(intervalUs_, 10 * MS)) {
            if (!lateNow_ || nowUs >= lastReportUs_ + intervalUs_) reportNow_ = true;
            lateNow_ = true;
        } else if (lateNow_) {
            lateNow_ = false;
            reportNow_ = true;
        }
        if (d.kind == SimDatagram::Kind::Sound) return;
        if (d.kind == SimDatagram::Kind::Idle) {
            seen(d.newest, nowUs);
            newerSeen_.try_emplace(d.newest, nowUs);
            return;
        }
        seen(d.frame, nowUs);
        if (d.frame <= settled_) return;
        Frame& f = frames_[d.frame];
        if (f.packets == 0) {
            f.ref = d.refFrame;
            f.plan = d.plan;
            f.first = nowUs;
            f.have.resize(d.plan.blocks);
        }
        f.packets++;
        const uint32_t block = f.plan.blockOf(d.shard);
        const uint32_t key = d.shard < f.plan.dataShards ? f.plan.positionOf(d.shard)
                                                         : 1000U + f.plan.rowOf(d.shard);
        f.have[block].insert(key);
        if (f.whole) return;
        for (uint32_t b = 0; b < f.plan.blocks; b++) {
            if (f.have[b].size() < f.plan.blockDataShards(b)) return;
        }
        f.whole = true;
        completed_++;
        timings_.push_front({d.frame, clock(f.first),
                             static_cast<uint16_t>(std::min<uint64_t>(nowUs - f.first, 65535)),
                             static_cast<uint16_t>(f.packets)});
        if (timings_.size() > REPORT_MAX_TIMINGS) timings_.pop_back();
        decodeAll(nowUs);
        if (completed_ >= (lateNow_ ? 1U : reportEvery_)) reportNow_ = true;
    }

    std::optional<ReportMessage> tick(uint64_t nowUs) {
        uint32_t gap = 0;
        if (holdsRef_) {
            for (uint32_t f = settled_ + 1; f <= highestFrame_ && gap == 0; f++) {
                const auto it = frames_.find(f);
                if (it != frames_.end() && it->second.whole) continue;
                const auto s = newerSeen_.find(f);
                if (s != newerSeen_.end() && nowUs - s->second >= MS) gap = f;
            }
        }
        if (gap != 0 && gap != lastGap_) reportNow_ = true;
        lastGap_ = gap;
        if (!holdsRef_ && !toldKey_) reportNow_ = true;
        toldKey_ = !holdsRef_;
        if (nowUs - lastReportUs_ >= 100 * MS) reportNow_ = true;
        if (!reportNow_ || received_ == 0) return std::nullopt;
        reportNow_ = false;
        lastReportUs_ = nowUs;
        completed_ = 0;
        ReportMessage r;
        r.needKeyframe = !holdsRef_;
        r.ackFrame = newestDecodable_;
        r.highestFrame = highestFrame_;
        r.highestPacket = static_cast<uint32_t>(highestPacket_ & UINT32_MAX);
        r.receivedPackets = received_;
        r.echoSendTimeUs = echoSend_;
        r.echoArrivalUs = hasEcho_ ? clock(echoAt_) : 0;
        r.holdUs = hasEcho_ ? static_cast<uint16_t>(std::min<uint64_t>(nowUs - echoAt_, 65535))
                            : REPORT_FIELD_SATURATED;
        while (!runs_.empty() && nowUs - runs_.front().first > SECOND) runs_.pop_front();
        uint64_t longest = 0;
        for (const auto& run : runs_) longest = std::max(longest, run.second);
        r.maxLossRun = static_cast<uint16_t>(std::min<uint64_t>(longest, 65535));
        r.timingCount = static_cast<uint8_t>(timings_.size());
        std::copy(timings_.begin(), timings_.end(), r.timing.begin());
        if (gap != 0) {
            r.gap = true;
            r.gapFrame = gap;
            const auto it = frames_.find(gap);
            if (it != frames_.end()) {
                r.neededCount = static_cast<uint8_t>(it->second.plan.blocks);
                for (uint32_t b = 0; b < it->second.plan.blocks; b++) {
                    const uint32_t need = it->second.plan.blockDataShards(b);
                    const auto have = static_cast<uint32_t>(it->second.have[b].size());
                    r.needed[b] = static_cast<uint8_t>(have < need ? need - have : 0);
                }
            }
        }
        return r;
    }

  private:
    struct Frame {
        uint32_t ref = 0;
        ShardPlan plan;
        uint64_t first = 0;
        uint32_t packets = 0;
        bool whole = false;
        std::vector<std::set<uint32_t>> have;
    };

    static uint32_t clock(uint64_t nowUs) {
        return static_cast<uint32_t>((nowUs + 123'456'789ULL) & UINT32_MAX);
    }
    void seen(uint32_t frame, uint64_t nowUs) {
        for (; highestFrame_ < frame; highestFrame_++) {
            if (highestFrame_ != 0) newerSeen_.try_emplace(highestFrame_, nowUs);
        }
    }
    void decodeAll(uint64_t nowUs) {
        bool any = true;
        while (any) {
            any = false;
            for (auto it = frames_.begin(); it != frames_.end(); ++it) {
                const bool can =
                    it->second.whole &&
                    (it->second.ref == 0 || (holdsRef_ && decoded_.contains(it->second.ref)));
                if (!can) continue;
                if (it->second.ref == 0) decoded_.clear();
                holdsRef_ = true;
                decoded_.insert(it->first);
                decodable[it->first] = nowUs;
                newestDecodable_ = it->first;
                settled_ = it->first;
                frames_.erase(frames_.begin(), std::next(it));
                any = true;
                break;
            }
        }
    }

    uint32_t reportEvery_;
    uint64_t intervalUs_;
    WindowedMinimum quickest_;
    std::optional<uint32_t> zero_;
    bool lateNow_ = false;
    std::map<uint32_t, Frame> frames_;
    std::set<uint32_t> decoded_;
    std::map<uint32_t, uint64_t> newerSeen_;
    std::deque<FrameTiming> timings_;
    std::deque<std::pair<uint64_t, uint64_t>> runs_;
    uint64_t highestPacket_ = 0;
    uint32_t received_ = 0;
    uint32_t highestFrame_ = 0;
    uint32_t settled_ = 0;
    uint32_t newestDecodable_ = 0;
    uint32_t completed_ = 0;
    uint32_t lastGap_ = 0;
    uint32_t echoSend_ = 0;
    uint64_t echoAt_ = 0;
    uint64_t lastReportUs_ = 0;
    bool hasEcho_ = false;
    bool reportNow_ = false;
    bool holdsRef_ = false;
    bool toldKey_ = false;
};

struct StreamSim {
    struct Config {
        uint32_t id = 0;
        uint32_t fps = 60;
        uint64_t startBps = 13'700'000;
        uint64_t capBps = 41'100'000;
        uint32_t reportEvery = 4;
        double wander = 0.2;
        bool withSound = false;
        bool paceLongFlights = true;
        uint32_t datagramLimit = MEDIA_DATAGRAM_MAX_BYTES;
    };

    StreamSim(const Config& cfg, uint64_t roundTripUs, uint64_t seed)
        : config(cfg), schedule(limitsOf(cfg), 0, watchOf(roundTripUs)),
          viewer(cfg.reportEvery, SECOND / cfg.fps), rng_{seed} {}

    static SendLimits limitsOf(const Config& c) {
        SendLimits l;
        l.bitrate = {static_cast<uint32_t>(SECOND / c.fps), c.startBps, 2 * MBPS, c.capBps};
        l.maxFrameBytes = MAX_FRAME_BYTES;
        l.maxReferenceDistance = 1;
        l.wireless = c.reportEvery > 1;
        return l;
    }
    static ReportWatch watchOf(uint64_t roundTripUs) {
        ReportWatch w;
        w.start(1'000, static_cast<uint32_t>(roundTripUs));
        return w;
    }

    void step(uint64_t nowUs, SharedPath& down, SharedPath& up) {
        if (nowUs >= nextPictureUs_) {
            nextPictureUs_ += SECOND / config.fps;
            fresh_ = true;
            capturedAt_ = nowUs;
        }
        if (config.withSound && nowUs >= nextSoundUs_) {
            nextSoundUs_ += 5 * MS;
            SimDatagram s;
            s.kind = SimDatagram::Kind::Sound;
            s.stream = config.id;
            s.number = packet_++;
            s.bytes = 120;
            s.sendTimeUs = static_cast<uint32_t>(nowUs & UINT32_MAX);
            down.send(nowUs, s);
        }
        continuePaced(nowUs, down);
        if (!paced_ && !encoding_) order(nowUs);
        if (encoding_ && nowUs >= encodedAt_) startFrame(nowUs, down);
        if (nowUs >= nextIdleUs_) {
            SimDatagram idle;
            idle.kind = SimDatagram::Kind::Idle;
            idle.stream = config.id;
            idle.number = packet_++;
            idle.bytes = 40;
            idle.sendTimeUs = static_cast<uint32_t>(nowUs & UINT32_MAX);
            idle.newest = lastFrame_;
            down.send(nowUs, idle);
            nextIdleUs_ = nowUs + 100 * MS;
        }
        if (auto r = viewer.tick(nowUs)) {
            if (lie) lie(nowUs, *r);
            SimDatagram d;
            d.kind = SimDatagram::Kind::Report;
            d.stream = config.id;
            d.number = reportNumber_++;
            d.bytes = 100;
            d.report = *r;
            up.send(nowUs, d);
        }
    }

    void hear(uint64_t nowUs, const SimDatagram& d, SharedPath& down) {
        if (paced_) {
            deferred_ = d;
            return;
        }
        handleReport(nowUs, d, down);
    }

    uint64_t rate() const { return schedule.controller().bitsPerSecond(); }

    Config config;
    FrameSchedule schedule;
    SimViewer viewer;
    std::map<uint32_t, uint64_t> captured;
    std::function<void(uint64_t, ReportMessage&)> lie;
    uint32_t cuts = 0;
    uint32_t holds = 0;
    uint32_t framesSent = 0;

  private:
    struct Paced {
        SentFlight flight;
        uint32_t nextShard = 0;
        uint64_t bytesSent = 0;
        uint64_t nextBurstUs = 0;
        bool changed = false;
        uint64_t orderedAt = 0;
        uint64_t capturedAt = 0;
    };

    double unit() { return static_cast<double>(rng_() >> 11U) * 0x1.0p-53; }

    void order(uint64_t nowUs) {
        const auto due = schedule.due(config.datagramLimit, false, nowUs);
        EXPECT(!due.askAgainUs || *due.askAgainUs > nowUs);
        if (due.order.kind == FrameKind::Skip) {
            orderedFrame_ = 0;
            return;
        }
        if (orderedFrame_ != due.order.frame) {
            orderedFrame_ = due.order.frame;
            orderedAt_ = nowUs;
        }
        if (capturedAt_ == 0 || (due.order.kind == FrameKind::Predicted && !fresh_)) return;
        taken_ = due.order;
        takenFresh_ = fresh_;
        takenCaptured_ = capturedAt_;
        fresh_ = false;
        encoding_ = true;
        encodedAt_ = nowUs + 3 * MS;
    }

    void emitShard(uint64_t nowUs, const SentFlight& f, uint32_t s, SharedPath& down) {
        SimDatagram d;
        d.kind = SimDatagram::Kind::Shard;
        d.stream = config.id;
        d.number = packet_++;
        d.frame = f.frame;
        d.refFrame = f.refFrame;
        d.plan = f.plan;
        d.shard = s;
        d.sendTimeUs = static_cast<uint32_t>(nowUs & UINT32_MAX);
        d.bytes = (s < f.plan.dataShards ? f.plan.bytesOf(s) : f.plan.shardBytes) +
                  static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
        down.send(nowUs, d);
    }

    void finishFlight(uint64_t nowUs, SentFlight f, bool changed, uint64_t orderedAt,
                      uint64_t capAt, SharedPath& down) {
        schedule.onFrameSent(f, changed, orderedAt, capAt);
        lastFrame_ = f.frame;
        framesSent++;
        captured[f.frame] = capAt;
        nextIdleUs_ = nowUs + SECOND / config.fps;
        if (const auto deferred = std::exchange(deferred_, std::nullopt)) {
            handleReport(nowUs, *deferred, down);
        }
    }

    void startFrame(uint64_t nowUs, SharedPath& down) {
        encoding_ = false;
        double cost = taken_.kind == FrameKind::Keyframe ? 3.0 : 1.0;
        if (config.wander > 0.0) cost *= 1.0 + config.wander * (2.0 * unit() - 1.0);
        const auto size = static_cast<uint32_t>(
            std::clamp(taken_.targetBytes * cost, 200.0, double(MAX_FRAME_BYTES)));
        SentFlight f;
        f.frame = taken_.frame;
        f.refFrame = taken_.refFrame;
        f.plan = planFrame(size, taken_.shardLimit);
        f.parityShards = schedule.controller().parityShards(f.plan, nowUs);
        f.firstSendUs = nowUs;
        const uint32_t total = f.plan.dataShards + f.parityShards;
        f.paceBps = config.paceLongFlights ? schedule.controller().flightPaceBps(total) : 0;
        if (f.paceBps == 0) {
            for (uint32_t s = 0; s < total; s++) emitShard(nowUs, f, s, down);
            f.lastPacketNumber = packet_ - 1;
            finishFlight(nowUs, f, takenFresh_, orderedAt_, takenCaptured_, down);
            return;
        }
        const uint32_t burst = std::min(SendController::FIRST_BURST_DATAGRAMS, total);
        uint64_t sentBytes = 0;
        for (uint32_t s = 0; s < burst; s++) {
            emitShard(nowUs, f, s, down);
            const uint32_t payload = s < f.plan.dataShards ? f.plan.bytesOf(s) : f.plan.shardBytes;
            sentBytes += payload + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
        }
        f.lastPacketNumber = packet_ - 1;
        paced_ = Paced{f,
                       burst,
                       sentBytes,
                       nowUs + SendController::flightOffsetUs(sentBytes, f.paceBps),
                       takenFresh_,
                       orderedAt_,
                       takenCaptured_};
        continuePaced(nowUs, down);
    }

    void continuePaced(uint64_t nowUs, SharedPath& down) {
        while (paced_ && nowUs >= paced_->nextBurstUs) {
            Paced& p = *paced_;
            const uint32_t total = p.flight.plan.dataShards + p.flight.parityShards;
            const uint32_t end =
                std::min(p.nextShard + SendController::PACE_BURST_DATAGRAMS, total);
            for (; p.nextShard < end; p.nextShard++) {
                emitShard(nowUs, p.flight, p.nextShard, down);
                const uint32_t payload = p.nextShard < p.flight.plan.dataShards
                                             ? p.flight.plan.bytesOf(p.nextShard)
                                             : p.flight.plan.shardBytes;
                p.bytesSent += payload + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
            }
            p.flight.lastPacketNumber = packet_ - 1;
            if (p.nextShard >= total) {
                const Paced done = p;
                paced_.reset();
                finishFlight(nowUs, done.flight, done.changed, done.orderedAt, done.capturedAt,
                             down);
                return;
            }
            p.nextBurstUs = p.flight.firstSendUs +
                            SendController::flightOffsetUs(p.bytesSent, p.flight.paceBps);
        }
    }

    void handleReport(uint64_t nowUs, const SimDatagram& d, SharedPath& down) {
        const uint64_t before = rate();
        const auto repair = schedule.onReport(d.report, d.number, nowUs);
        if (rate() < before) cuts++;
        const bool full = schedule.pathWait().full();
        if (full && !wasFull_) holds++;
        wasFull_ = full;
        if (!repair) return;
        for (uint32_t b = 0; b < repair->flight.plan.blocks; b++) {
            for (uint32_t r = 0; r < repair->blocks[b].count; r++) {
                emitShard(nowUs, repair->flight,
                          repair->flight.plan.parityShardAt(b, repair->blocks[b].firstRow + r),
                          down);
            }
        }
    }

    satellite::test::SplitMix64 rng_;
    std::optional<Paced> paced_;
    std::optional<SimDatagram> deferred_;
    uint64_t packet_ = 0;
    uint64_t reportNumber_ = 0;
    uint64_t nextPictureUs_ = 1'000;
    uint64_t nextSoundUs_ = 1'000;
    uint64_t nextIdleUs_ = 1'000;
    uint64_t capturedAt_ = 0;
    uint64_t orderedAt_ = 0;
    uint64_t encodedAt_ = 0;
    uint64_t takenCaptured_ = 0;
    uint32_t orderedFrame_ = 0;
    uint32_t lastFrame_ = 0;
    bool fresh_ = false;
    bool encoding_ = false;
    bool takenFresh_ = false;
    bool wasFull_ = false;
    FrameOrder taken_;
};

void runNetwork(uint64_t& nowUs, uint64_t forUs, SharedPath& down, SharedPath& up,
                std::vector<StreamSim*>& streams) {
    constexpr uint64_t STEP = 100;
    const uint64_t until = nowUs + forUs;
    for (; nowUs < until; nowUs += STEP) {
        for (StreamSim* s : streams) s->step(nowUs, down, up);
        while (auto a = down.arrived(nowUs)) {
            streams[a->second.stream]->viewer.take(a->first, a->second);
        }
        while (auto a = up.arrived(nowUs)) {
            streams[a->second.stream]->hear(a->first, a->second, down);
        }
    }
}

struct Metrics {
    double ageLaterMs = 0;
    double gapAnyMs = 0;
    double waitLaterMs = 0;
    double fps = 0;
};

Metrics measure(const StreamSim& s, uint64_t atUs, uint64_t nowUs) {
    Metrics m;
    uint64_t last = atUs;
    uint32_t shown = 0;
    for (const auto& [frame, when] : s.viewer.decodable) {
        if (when < atUs) continue;
        const double age = static_cast<double>(when - s.captured.at(frame)) / 1000.0;
        const double gap = static_cast<double>(when - last) / 1000.0;
        last = when;
        shown++;
        m.gapAnyMs = std::max(m.gapAnyMs, gap);
        if (when >= atUs + SECOND) m.ageLaterMs = std::max(m.ageLaterMs, age);
    }
    m.fps = static_cast<double>(shown) / (static_cast<double>(nowUs - atUs) / 1e6);
    m.waitLaterMs = static_cast<double>(s.viewer.longestWaitUs) / 1000.0;
    return m;
}

// ---- unit tests of PathWait and M9 pacing primitives ---------------------------------

void testPathWaitUnit() {
    TEST("PathWait Rule A: slow flight + growing wait holds, and fast flight widens");
    PathWait wait(16'667);
    wait.onFlightSent({1, 20, 1472, 20, 0});
    wait.onFlightSent({2, 20, 1472, 40, 0});
    ReportMessage r;
    r.receivedPackets = 20;
    r.highestPacket = 20;
    r.echoSendTimeUs = 1'000;
    r.echoArrivalUs = 2'000; // baseline delay 1 ms
    EXPECT(wait.onReport(r, 2'000) == PathWait::Turn::None);
    EXPECT(!wait.full());

    // Wait begins (> 1 interval)
    r.receivedPackets = 30;
    r.highestPacket = 30;
    r.echoSendTimeUs = 20'000;
    r.echoArrivalUs = 40'000; // late = 19 ms > 16.7 ms
    EXPECT(wait.onReport(r, 40'000) == PathWait::Turn::None);

    // Grows past 2 intervals (33.3 ms) with a slow flight (20 ms > 0.9 * 16.7 ms)
    wait.onFlightSent({3, 20, 1472, 60, 0});
    r.receivedPackets = 45;
    r.highestPacket = 45;
    r.echoSendTimeUs = 37'000;
    r.echoArrivalUs = 78'000; // late = 40 ms
    r.timingCount = 1;
    r.timing[0] = {2, 55'000, 19'000, 20}; // wholeUs = 19000 * 20 / 19 = 20 ms
    EXPECT(wait.onReport(r, 78'000) == PathWait::Turn::Full);
    EXPECT(wait.full());
    EXPECT(wait.carriedBps() > 0);

    // A fast flight (< interval / 2) ends the hold with Widened
    r.receivedPackets = 60;
    r.highestPacket = 60;
    r.echoSendTimeUs = 80'000;
    r.echoArrivalUs = 82'000;             // late = 1 ms
    r.timing[0] = {3, 81'000, 1'000, 20}; // wholeUs = 1.05 ms < 8.3 ms
    EXPECT(wait.onReport(r, 82'000) == PathWait::Turn::Widened);
    EXPECT(!wait.full());

    TEST("PathWait Rule A: a hold always ends, whatever the reports say");
    PathWait stuck(16'667);
    stuck.onFlightSent({1, 20, 1472, 20, 0});
    stuck.onFlightSent({2, 20, 1472, 40, 0});
    ReportMessage lie;
    lie.receivedPackets = 10;
    lie.highestPacket = 10;
    lie.echoSendTimeUs = 1'000;
    lie.echoArrivalUs = 2'000;
    EXPECT(stuck.onReport(lie, 2'000) == PathWait::Turn::None);
    lie.receivedPackets = 15;
    lie.highestPacket = 15;
    lie.echoSendTimeUs = 10'000;
    lie.echoArrivalUs = 30'000; // late = 19 ms
    EXPECT(stuck.onReport(lie, 30'000) == PathWait::Turn::None);
    lie.receivedPackets = 25;
    lie.highestPacket = 25;
    lie.echoSendTimeUs = 20'000;
    lie.echoArrivalUs = 70'000; // late = 49 ms
    lie.timingCount = 1;
    lie.timing[0] = {1, 45'000, 22'000, 20};
    EXPECT(stuck.onReport(lie, 70'000) == PathWait::Turn::Full);
    EXPECT(stuck.full());
    // Viewer keeps lying with the same high delay and never advances highestPacket past flight 2.
    bool ended = false;
    for (uint64_t t = 100'000; t <= 3'000'000; t += 50'000) {
        lie.echoSendTimeUs = static_cast<uint32_t>(t - 60'000);
        lie.echoArrivalUs = static_cast<uint32_t>(t);
        if (stuck.onReport(lie, t) == PathWait::Turn::Emptied) {
            ended = true;
            break;
        }
    }
    EXPECT(ended);
    EXPECT(!stuck.full());

    TEST("PathWait Rule A + M9: a paced flight arriving at its pace rate never counts as slow");
    PathWait paced(16'667);
    paced.onFlightSent({1, 60, 1472, 60, 40 * MBPS});
    paced.onFlightSent({2, 60, 1472, 120, 40 * MBPS});
    ReportMessage pr;
    pr.receivedPackets = 10;
    pr.highestPacket = 10;
    pr.echoSendTimeUs = 1'000;
    pr.echoArrivalUs = 2'000;
    paced.onReport(pr, 2'000);
    pr.receivedPackets = 20;
    pr.highestPacket = 20;
    pr.echoSendTimeUs = 10'000;
    pr.echoArrivalUs = 30'000;
    paced.onReport(pr, 30'000);
    // Flight 1 took ~17.6 ms (> 0.9 * 16.7 ms) because we paced it at 40 Mbit/s!
    pr.receivedPackets = 70;
    pr.highestPacket = 70;
    pr.echoSendTimeUs = 40'000;
    pr.echoArrivalUs = 85'000; // late = 44 ms
    pr.timingCount = 1;
    pr.timing[0] = {1, 50'000, 17'400, 60}; // 59 * 1472 * 8e6 / 17400 = 39.9 Mbit/s >= 90% of 40M
    EXPECT(paced.onReport(pr, 85'000) == PathWait::Turn::None);
    EXPECT(!paced.full());

    TEST("M9 pacing primitives: <= 32 datagrams or no sample is unpaced; peak is max, not p25");
    SendLimits limits;
    limits.bitrate = {16'667, 55 * MBPS, 2 * MBPS, 150 * MBPS};
    SendController ctrl(limits);
    EXPECT_EQ(ctrl.flightPaceBps(32), 0ULL);
    EXPECT_EQ(ctrl.flightPaceBps(90), 0ULL); // no sample yet
    EXPECT_EQ(SendController::paceBurstDatagrams(7'500'000ULL),
              SendController::PACE_BURST_DATAGRAMS);
    EXPECT_EQ(SendController::paceBurstDatagrams(79'999'999ULL),
              SendController::PACE_BURST_DATAGRAMS);
    EXPECT_EQ(SendController::paceBurstDatagrams(80'000'000ULL), 32U);
    EXPECT_EQ(SendController::paceBurstDatagrams(150'000'000ULL), 32U);
    CapacityEstimate cap;
    for (int i = 0; i < 12; i++) cap.add(50 * MBPS);
    cap.add(100 * MBPS);
    EXPECT(cap.bitsPerSecond() == 50 * MBPS);
    EXPECT(cap.peakBitsPerSecond() == 100 * MBPS);

    TEST("PathEstimator M9: a paced flight raises peak by up to a quarter, never counts as slow");
    PathEstimator est;
    for (uint32_t f = 1; f <= 16; f++) {
        const uint64_t sendUs = uint64_t{f} * 16'667;
        est.onFrameTiming({f, static_cast<uint32_t>(sendUs), 3'533, 31},
                          {sendUs, 31, 1472, false, 2, 0}, sendUs + 4'000);
    }
    const uint64_t peakBefore = need(est.peakCapacityBps());
    EXPECT(peakBefore > 95 * MBPS && peakBefore < 105 * MBPS);
    const uint64_t pace = peakBefore * 125 / 100;
    // Arrives even faster than pace (e.g. 200 Mbit/s burst) -> clamped to pace (+25%),
    // capacityAtLeast
    const auto rPaced =
        est.onFrameTiming({17, 300'000, 4'500, 60}, {299'000, 60, 1472, false, 6, pace}, 305'000);
    EXPECT(rPaced.capacityAtLeast);
    EXPECT(!rPaced.flightUs.has_value());
    EXPECT_EQ(need(est.peakCapacityBps()), pace);

    TEST("PathWait Rule A: a 2-packet timing with a short tail shard does not falsely widen or "
         "block a hold");
    {
        PathWait tiny(16'667);
        tiny.onFlightSent({1, 20, 1472, 20, 0});
        tiny.onFlightSent({2, 20, 1472, 40, 0});
        ReportMessage tr;
        tr.receivedPackets = 20;
        tr.highestPacket = 20;
        tr.echoSendTimeUs = 1'000;
        tr.echoArrivalUs = 2'000;
        EXPECT(tiny.onReport(tr, 2'000) == PathWait::Turn::None);

        // Queue builds on a 1 Mbit/s path and enters Full.
        tr.receivedPackets = 30;
        tr.highestPacket = 30;
        tr.echoSendTimeUs = 20'000;
        tr.echoArrivalUs = 40'000;
        EXPECT(tiny.onReport(tr, 40'000) == PathWait::Turn::None);
        tiny.onFlightSent({3, 4, 872, 44, 0});
        tiny.onFlightSent({4, 4, 872, 48, 0});
        tr.receivedPackets = 38;
        tr.highestPacket = 38;
        tr.echoSendTimeUs = 40'000;
        tr.echoArrivalUs = 100'000; // late = 59 ms, delivered ~ 1.5 Mbit/s
        EXPECT(tiny.onReport(tr, 100'000) == PathWait::Turn::Full);
        EXPECT(tiny.full());

        // Frame 3 had 2 data shards + 2 parity (4 datagrams total); shard 2 was a tiny tail so
        // spanUs between the 2 data packets was only 50 us. That must NOT declare Widened!
        tr.receivedPackets = 42;
        tr.highestPacket = 42;
        tr.echoSendTimeUs = 60'000;
        tr.echoArrivalUs = 240'000; // late = 179 ms, still heavily queued
        tr.timingCount = 1;
        tr.timing[0] = {3, 239'950, 50, 2};
        EXPECT(tiny.onReport(tr, 240'000) == PathWait::Turn::None);
        EXPECT(tiny.full());
    }

    TEST("PathWait bytesThrough handles 0x80000000U packet wrap without signed overflow");
    {
        PathWait wrap(16'667);
        wrap.onFlightSent({1, 20, 1472, 20U, 0});
        ReportMessage wr;
        wr.receivedPackets = 20;
        wr.highestPacket = 20U;
        wr.echoSendTimeUs = 1'000;
        wr.echoArrivalUs = 2'000;
        EXPECT(wrap.onReport(wr, 2'000) == PathWait::Turn::None);

        // First late report initializes begin() with fromPacket_ = 20U + 0x7FFFFFF0U.
        wr.receivedPackets = 25;
        wr.highestPacket = 20U + 0x7FFFFFF0U;
        wr.echoSendTimeUs = 20'000;
        wr.echoArrivalUs = 45'000; // late = 24 ms > intervalUs_
        EXPECT(wrap.onReport(wr, 45'000) == PathWait::Turn::None);

        // Next late report sends highestPacket == lastPacket + 0x80000000U (clockDifference ==
        // INT32_MIN) so readDelivered() invokes bytesThrough() on the exact wrap boundary.
        wr.receivedPackets = 35;
        wr.highestPacket = 20U + 0x80000000U;
        wr.echoSendTimeUs = 40'000;
        wr.echoArrivalUs = 70'000; // tookUs = 25 ms >= intervalUs_/2, passed = 16 > 0
        EXPECT(wrap.onReport(wr, 70'000) == PathWait::Turn::None);
        EXPECT_EQ(wrap.deliveredBps(), 0ULL);
    }
}

// ---- all 11 rows of brief 2e section 2.1/2.2 table -----------------------------------

void testAcceptanceTable() {
    const auto runDrop = [](uint32_t fps, uint64_t startBps, uint64_t capBps, uint64_t downStart,
                            uint64_t downEnd, uint64_t queueUs, double upLoss = 0.0) {
        SimPathShape d{downStart, 2 * MS, queueUs};
        SimPathShape u{downStart, 2 * MS, queueUs};
        u.loss = upLoss;
        SharedPath down(d, 1), up(u, 2);
        StreamSim s({0, fps, startBps, capBps, 4, 0.2, false, true}, 4 * MS, 3);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        const uint64_t at = nowUs;
        down.shape.bps = downEnd;
        s.viewer.longestWaitUs = 0;
        runNetwork(nowUs, SECOND, down, up, list);
        s.viewer.longestWaitUs = 0;
        runNetwork(nowUs, 9 * SECOND, down, up, list);
        return std::pair{measure(s, at, nowUs), s.rate()};
    };

    TEST("table 1: 100 -> 3 Mbit/s, queue 1,000 ms: oldest picture after first second <= 30 ms");
    {
        const auto [m, rate] = runDrop(60, 13'700'000, 41'100'000, 100 * MBPS, 3 * MBPS, 1000 * MS);
        EXPECT_TELLING(m.ageLaterMs <= 30.0, "ageLater=" << m.ageLaterMs << " ms");
        EXPECT(m.fps >= 50.0 && rate <= 3 * MBPS);
    }

    TEST("table 2: 100 -> 3 Mbit/s, queue 60 ms: longest gap <= 250 ms");
    {
        const auto [m, rate] = runDrop(60, 13'700'000, 41'100'000, 100 * MBPS, 3 * MBPS, 60 * MS);
        EXPECT_TELLING(m.gapAnyMs <= 250.0, "gap=" << m.gapAnyMs << " ms");
        EXPECT(m.ageLaterMs <= 30.0 && rate <= 3 * MBPS);
    }

    TEST("table 3: 100 -> 20 while at ~58 Mbit/s: longest wait after first second <= 30 ms");
    {
        const auto [m, rate] = runDrop(60, 41 * MBPS, 123 * MBPS, 100 * MBPS, 20 * MBPS, 400 * MS);
        EXPECT_TELLING(m.waitLaterMs <= 30.0, "waitLater=" << m.waitLaterMs << " ms");
        EXPECT(m.ageLaterMs <= 35.0 && rate <= 20 * MBPS);
    }

    TEST("table 4: 120 fps on 3 Mbit/s: >= 80 fps and oldest <= 65 ms");
    {
        const auto [m, rate] = runDrop(120, 20 * MBPS, 60 * MBPS, 100 * MBPS, 3 * MBPS, 1000 * MS);
        EXPECT_TELLING(m.fps >= 80.0 && m.ageLaterMs <= 65.0,
                       "fps=" << m.fps << " age=" << m.ageLaterMs);
        EXPECT(rate <= 3 * MBPS);
    }

    TEST("table 5: 60 fps on 1.5 Mbit/s: >= 35 fps and oldest after first second <= 85 ms");
    {
        const auto [m, rate] =
            runDrop(60, 13'700'000, 41'100'000, 100 * MBPS, 1'500'000, 1000 * MS);
        EXPECT_TELLING(m.fps >= 35.0 && m.ageLaterMs <= 85.0,
                       "fps=" << m.fps << " age=" << m.ageLaterMs);
        EXPECT(rate == 2 * MBPS);
    }

    TEST("table 6: every delay +9 to +100 ms: no cut, rate stays >= before");
    for (const uint64_t step : {9 * MS, 40 * MS, 100 * MS}) {
        SimPathShape p{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 11), up(p, 12);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 13);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        const uint64_t before = s.rate();
        const uint32_t cutsBefore = s.cuts;
        down.shape.delayUs += step;
        runNetwork(nowUs, 3 * SECOND, down, up, list);
        EXPECT_EQ(s.cuts, cutsBefore);
        EXPECT(s.rate() >= before);
    }

    TEST("table 7: radio gaps of 30, 60, 100 ms: no cut and no pause");
    for (const uint64_t gap : {30 * MS, 60 * MS, 100 * MS}) {
        SimPathShape p{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 21), up(p, 22);
        down.holdWhile.push_back({10 * SECOND + 5 * MS, 10 * SECOND + 5 * MS + gap});
        up.holdWhile.push_back({10 * SECOND + 5 * MS, 10 * SECOND + 5 * MS + gap});
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 23);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 15 * SECOND, down, up, list);
        EXPECT_EQ(s.cuts, 0U);
        EXPECT_EQ(s.holds, 0U);
    }

    TEST("table 8: a download putting 100 or 250 ms into the same queue: high rate, tiny gap");
    for (const uint64_t top : {100 * MS, 250 * MS}) {
        SimPathShape p{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 31), up(p, 32);
        down.foreign = [top](uint64_t now) -> uint64_t {
            if (now < 10 * SECOND || now >= 25 * SECOND) return 0;
            const uint64_t t = now - 10 * SECOND;
            if (t < 400 * MS) return top * t / (400 * MS);
            const double phase = static_cast<double>((t - 400 * MS) % (4 * SECOND)) / 4e6;
            return static_cast<uint64_t>(static_cast<double>(top) * (0.7 + 0.3 * phase));
        };
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 33);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        const uint64_t at = nowUs;
        double sum = 0.0;
        int n = 0;
        while (nowUs < 25 * SECOND) {
            runNetwork(nowUs, 200 * MS, down, up, list);
            sum += static_cast<double>(s.rate()) / 1e6;
            n++;
        }
        const Metrics m = measure(s, at, nowUs);
        EXPECT_TELLING(sum / n >= 20.0, "mean rate=" << sum / n);
        EXPECT_TELLING(m.gapAnyMs <= 45.0, "longest gap=" << m.gapAnyMs);
    }

    TEST("table 9: 200 -> 8 -> 200 Mbit/s: rate 10 s after wide again >= 20 Mbit/s");
    {
        SimPathShape p{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 41), up(p, 42);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 43);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        down.shape.bps = 8 * MBPS;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        EXPECT(s.rate() < 8 * MBPS);
        down.shape.bps = 200 * MBPS;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        EXPECT_TELLING(s.rate() >= 20 * MBPS, "rate=" << s.rate() / 1e6);
    }

    TEST("table 10: busy radio 4 ms each 40 ms with 0.5% loss reaches cap in 30 s");
    {
        SimPathShape d{200 * MBPS, 2 * MS, 400 * MS};
        d.busyEveryUs = 40 * MS;
        d.busyLastsUs = 4 * MS;
        d.loss = 0.005;
        SimPathShape u{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(d, 51), up(u, 52);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 53);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 30 * SECOND, down, up, list);
        EXPECT_TELLING(s.rate() >= 38 * MBPS, "rate=" << s.rate() / 1e6);
    }

    TEST("table 11: crowded radio 64 KB each 50 ms: 95% younger than 80 ms, rate >= 7 Mbit/s");
    {
        SimPathShape d{200 * MBPS, 2 * MS, 1000 * MS};
        SimPathShape u{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(d, 61), up(u, 62);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 63);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        down.shape.lumpEveryUs = 50 * MS;
        down.shape.lumpBytes = 64'000;
        const uint64_t at = nowUs;
        runNetwork(nowUs, 30 * SECOND, down, up, list);
        std::vector<double> ages;
        for (const auto& [f, when] : s.viewer.decodable) {
            if (when >= at) ages.push_back(static_cast<double>(when - s.captured.at(f)) / 1000.0);
        }
        std::sort(ages.begin(), ages.end());
        const double p95 = ages.empty() ? 9999.0 : ages[ages.size() * 95 / 100];
        EXPECT_TELLING(p95 <= 80.0, "p95=" << p95 << " ms");
        EXPECT_TELLING(s.rate() >= 7 * MBPS, "rate=" << s.rate() / 1e6);
    }

    TEST("table + lost reports: 100 -> 6 Mbit/s with 2% and 10% report loss holds and recovers");
    for (const double upLoss : {0.02, 0.10}) {
        const auto [m, rate] =
            runDrop(60, 13'700'000, 41'100'000, 100 * MBPS, 6 * MBPS, 400 * MS, upLoss);
        EXPECT_TELLING(m.ageLaterMs <= 30.0 && m.fps >= 50.0 && rate <= 6 * MBPS,
                       "upLoss=" << upLoss << " age=" << m.ageLaterMs << " fps=" << m.fps);
    }
}

// ---- the 5 new scenarios from brief 2e section 2.1 -----------------------------------

void testUntestedScenarios() {
    TEST("stream + sound in the same queue: sound wait stays bounded as path collapses");
    {
        SimPathShape p{100 * MBPS, 2 * MS, 1000 * MS};
        SharedPath down(p, 71), up(p, 72);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, true, true}, 4 * MS, 73);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        down.shape.bps = 3 * MBPS;
        s.viewer.longestWaitUs = 0;
        s.viewer.longestSoundWaitUs = 0;
        runNetwork(nowUs, SECOND, down, up, list);
        const uint64_t picFirst = s.viewer.longestWaitUs;
        const uint64_t sndFirst = s.viewer.longestSoundWaitUs;
        // Sound shares the queue and must never wait significantly longer than the picture.
        EXPECT_TELLING(sndFirst <= picFirst + 10 * MS,
                       "sound=" << sndFirst / 1000 << "ms pic=" << picFirst / 1000 << "ms");
        s.viewer.longestWaitUs = 0;
        s.viewer.longestSoundWaitUs = 0;
        const uint32_t soundsBefore = s.viewer.sounds;
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        EXPECT_TELLING(s.viewer.longestSoundWaitUs <= s.viewer.longestWaitUs + 10 * MS &&
                           s.viewer.longestSoundWaitUs <= 35 * MS,
                       "soundLater=" << s.viewer.longestSoundWaitUs / 1000 << "ms");
        EXPECT(s.viewer.sounds >= soundsBefore + 900); // ~200 sound packets/s, none starved
    }

    TEST("two streams in the same queue: neither starves the other");
    {
        SimPathShape p{20 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 81), up(p, 82);
        StreamSim a({0, 60, 12 * MBPS, 30 * MBPS, 4, 0.1, true, true}, 4 * MS, 83);
        StreamSim b({1, 60, 12 * MBPS, 30 * MBPS, 4, 0.1, false, true}, 4 * MS, 84);
        std::vector<StreamSim*> list{&a, &b};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 15 * SECOND, down, up, list);
        const uint64_t at = nowUs;
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        const Metrics ma = measure(a, at, nowUs);
        const Metrics mb = measure(b, at, nowUs);
        EXPECT_TELLING(ma.fps >= 45.0 && mb.fps >= 45.0, "fpsA=" << ma.fps << " fpsB=" << mb.fps);
        EXPECT_TELLING(a.rate() >= 4 * MBPS && b.rate() >= 4 * MBPS,
                       "rateA=" << a.rate() / 1e6 << " rateB=" << b.rate() / 1e6);
    }

    TEST("a crowd that goes away: ceiling expires and rate climbs back; two waits in succession");
    {
        SimPathShape d{200 * MBPS, 2 * MS, 1000 * MS};
        SimPathShape u{200 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(d, 91), up(u, 92);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 93);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        // Crowd arrives for 8 s (triggers Rule B and sets 10 s ceiling)
        down.shape.lumpEveryUs = 50 * MS;
        down.shape.lumpBytes = 64'000;
        runNetwork(nowUs, 8 * SECOND, down, up, list);
        EXPECT(s.rate() < 12 * MBPS);
        // Crowd goes away: after the 10 s ceiling expires, rate climbs back cleanly.
        down.shape.lumpEveryUs = 0;
        down.shape.lumpBytes = 0;
        runNetwork(nowUs, 30 * SECOND, down, up, list);
        EXPECT_TELLING(s.rate() >= 18 * MBPS, "rate after crowd left=" << s.rate() / 1e6);
        // Two waits in quick succession (collapse, recover, collapse again)
        down.shape.bps = 5 * MBPS;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        EXPECT(s.rate() <= 5 * MBPS);
        down.shape.bps = 200 * MBPS;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        down.shape.bps = 5 * MBPS;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        EXPECT(s.rate() <= 5 * MBPS);
        down.shape.bps = 200 * MBPS;
        runNetwork(nowUs, 8 * SECOND, down, up, list);
        EXPECT_TELLING(s.rate() >= 14 * MBPS, "rate after double wait=" << s.rate() / 1e6);
    }

    TEST("reports held just as a hold begins or ends: hold still ends and picture goes on");
    {
        SimPathShape d{100 * MBPS, 2 * MS, 1000 * MS};
        SimPathShape u{100 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(d, 101), up(u, 102);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.2, false, true}, 4 * MS, 103);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        down.shape.bps = 3 * MBPS;
        // Hold reports for 120 ms right around when hold begins and when it ends.
        up.holdWhile.push_back({nowUs + 40 * MS, nowUs + 160 * MS});
        up.holdWhile.push_back({nowUs + 240 * MS, nowUs + 360 * MS});
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        EXPECT(!s.schedule.pathWait().full());
        EXPECT(s.rate() <= 3 * MBPS);
        const uint32_t before = s.framesSent;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        EXPECT(s.framesSent >= before + 90);
    }

    TEST("below-floor path (1 Mbit/s with 2 Mbit/s floor) holds via Full instead of "
         "Crowded/Foreign");
    {
        // Rule A must fire before Rule B so a path slower than floorBps holds frames rather
        // than entering Easing (which cannot cut below floorBps) and falsely declaring Foreign.
        SimPathShape d{100 * MBPS, 2 * MS, 1500 * MS};
        SimPathShape u{100 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(d, 141), up(u, 142);
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.0, false, true}, 4 * MS, 143);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        down.shape.bps = 1 * MBPS;
        runNetwork(nowUs, 2 * SECOND, down, up, list);
        // After the initial collapse drains, steady-state delay must stay well under 250 ms
        // (without Rule A first, Crowded->Foreign re-zeros delay and piles up > 1,000 ms).
        s.viewer.longestWaitUs = 0;
        const uint32_t framesBefore = s.framesSent;
        runNetwork(nowUs, 4 * SECOND, down, up, list);
        EXPECT(s.framesSent >= framesBefore + 40);
        EXPECT_TELLING(s.viewer.longestWaitUs < 250 * MS,
                       "below-floor steady wait " << s.viewer.longestWaitUs / 1000 << " ms");
    }

    TEST("a viewer that lies in echoArrivalUs, timing, or both stays bounded and never locks");
    for (const int mode : {0, 1, 2}) {
        SimPathShape p{100 * MBPS, 2 * MS, 400 * MS};
        SharedPath down(p, 111 + static_cast<uint64_t>(mode)),
            up(p, 121 + static_cast<uint64_t>(mode));
        StreamSim s({0, 60, 13'700'000, 41'100'000, 4, 0.1, false, true}, 4 * MS, 131);
        satellite::test::SplitMix64 evil{0xCAFE + static_cast<uint64_t>(mode)};
        s.lie = [mode, &evil](uint64_t, ReportMessage& r) {
            if (mode == 0 || mode == 2) r.echoArrivalUs += static_cast<uint32_t>(evil() % 500'000);
            if (mode == 1 || mode == 2) {
                for (uint8_t i = 0; i < r.timingCount; i++) {
                    r.timing[i].spanUs = static_cast<uint16_t>(evil());
                    r.timing[i].firstArrivalUs += static_cast<uint32_t>(evil() % 500'000);
                }
            }
        };
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 10 * SECOND, down, up, list);
        EXPECT(s.rate() >= 2 * MBPS && s.rate() <= 41'100'000);
        // Must never get permanently stuck silent.
        const uint32_t before = s.framesSent;
        runNetwork(nowUs, 4 * SECOND, down, up, list);
        EXPECT(s.framesSent > before);
    }
}

// ---- M9: 100 Mbit/s port behind a 128 KB switch at 4K60 55 Mbit/s --------------------

void testMultiBurstSwitch() {
    constexpr uint64_t SWITCH_BYTES = uint64_t{128} * 1024;
    const auto runSwitch = [](bool paced) {
        SimPathShape d{100 * MBPS, 1 * MS, 200 * MS, SWITCH_BYTES};
        SimPathShape u{100 * MBPS, 1 * MS, 200 * MS, 0};
        SharedPath down(d, 201), up(u, 202);
        StreamSim s({0, 60, 55 * MBPS, 55 * MBPS, 1, 0.2, false, paced}, 2 * MS, 203);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        // Let the first few frames settle capacity measurement (no sample yet on frame 1).
        runNetwork(nowUs, SECOND, down, up, list);
        const uint64_t dropsBefore = down.droppedByQueue;
        const uint32_t framesBefore = s.framesSent;
        down.resetPeakSwitchBytes();
        runNetwork(nowUs, 5 * SECOND, down, up, list);
        return std::tuple{down.droppedByQueue - dropsBefore, s.framesSent - framesBefore,
                          s.viewer.decodable.size(), down.peakSwitchBytes()};
    };

    TEST(
        "M9: 4K60 55 Mbit/s into a 100 Mbit/s 128 KB switch drops unpaced and loses nothing paced");
    const auto [unpacedDrops, unpacedFrames, unpacedDec, unpacedPeak] = runSwitch(false);
    const auto [pacedDrops, pacedFrames, pacedDec, pacedPeak] = runSwitch(true);
    std::printf(
        "  128 KB switch: unpaced drops=%llu peak=%llu B; paced drops=%llu peak=%llu B\n",
        static_cast<unsigned long long>(unpacedDrops), static_cast<unsigned long long>(unpacedPeak),
        static_cast<unsigned long long>(pacedDrops), static_cast<unsigned long long>(pacedPeak));
    EXPECT(unpacedDrops > 0);
    EXPECT_EQ(pacedDrops, 0ULL);
    EXPECT(pacedFrames >= 280);
    EXPECT(pacedDec >= unpacedDec);

    TEST("M9: last datagram of a paced 4K60 flight arrives within 0.5 ms of unpaced");
    // Measure exact arrival time of the last datagram of a 93-datagram flight on a 100 Mbit/s port.
    auto arrivalOfLast = [](bool paced) {
        SimPathShape d{100 * MBPS, 1 * MS, 200 * MS, 0};
        SharedPath path(d, 301);
        constexpr uint32_t DATAGRAMS = 93;
        constexpr uint32_t BYTES = 1472;
        const uint64_t paceBps = paced ? (98'133'333ULL * 125 / 100) : 0; // 1.25x 100 Mbit/s wire
        uint64_t sentBytes = 0;
        uint64_t burstUs = 1'000;
        uint32_t sent = 0;
        while (sent < DATAGRAMS) {
            const uint32_t burst = sent == 0 ? SendController::FIRST_BURST_DATAGRAMS
                                             : SendController::PACE_BURST_DATAGRAMS;
            const uint32_t count = std::min(burst, DATAGRAMS - sent);
            for (uint32_t i = 0; i < count; i++) {
                SimDatagram dg;
                dg.number = sent + i;
                dg.bytes = BYTES;
                path.send(burstUs, dg);
                sentBytes += BYTES;
            }
            sent += count;
            if (paced) burstUs = 1'000 + SendController::flightOffsetUs(sentBytes, paceBps);
        }
        uint64_t last = 0;
        for (uint64_t t = 1'000; t < 100 * MS; t += 10) {
            while (auto a = path.arrived(t)) last = a->first;
        }
        return last;
    };
    const uint64_t unpacedLast = arrivalOfLast(false);
    const uint64_t pacedLast = arrivalOfLast(true);
    EXPECT_TELLING(pacedLast <= unpacedLast + 500,
                   "unpaced=" << unpacedLast << " paced=" << pacedLast);

    TEST("M9 + Rule D: paced flights do not cap capacity when a 100 Mbit/s path widens to 200");
    {
        SimPathShape d{100 * MBPS, 1 * MS, 200 * MS, 0};
        SimPathShape u{100 * MBPS, 1 * MS, 200 * MS, 0};
        SharedPath down(d, 401), up(u, 402);
        StreamSim s({0, 60, 55 * MBPS, 110 * MBPS, 1, 0.0, false, true}, 2 * MS, 403);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 4 * SECOND, down, up, list);
        EXPECT(need(s.schedule.controller().peakCapacityBps()) < 105 * MBPS);
        down.shape.bps = 200 * MBPS;
        runNetwork(nowUs, 15 * SECOND, down, up, list);
        EXPECT_TELLING(need(s.schedule.controller().peakCapacityBps()) > 180 * MBPS,
                       "peak=" << need(s.schedule.controller().peakCapacityBps()) / 1e6);
        EXPECT_TELLING(s.rate() >= 80 * MBPS, "rate=" << s.rate() / 1e6);
    }

    TEST("M9 + Rule A: paced flights still trigger Rule A when a 100 Mbit/s path collapses to 10");
    {
        SimPathShape d{100 * MBPS, 1 * MS, 400 * MS, 0};
        SimPathShape u{100 * MBPS, 1 * MS, 400 * MS, 0};
        SharedPath down(d, 501), up(u, 502);
        StreamSim s({0, 60, 55 * MBPS, 60 * MBPS, 1, 0.0, false, true}, 2 * MS, 503);
        std::vector<StreamSim*> list{&s};
        uint64_t nowUs = 1'000;
        runNetwork(nowUs, 3 * SECOND, down, up, list);
        down.shape.bps = 10 * MBPS;
        runNetwork(nowUs, 4 * SECOND, down, up, list);
        EXPECT(s.holds >= 1);
        EXPECT_TELLING(s.rate() <= 10 * MBPS, "rate=" << s.rate() / 1e6);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_path_wait", [] {
        testPathWaitUnit();
        testAcceptanceTable();
        testUntestedScenarios();
        testMultiBurstSwitch();
    });
}
