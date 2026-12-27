// SPDX-License-Identifier: LGPL-3.0-or-later

// The far end of the media lane for the sender's tests: a viewer that follows the
// contract's rules for frames and writes its reports, and a path that loses,
// reorders, delays and limits what crosses it. Time is a number the test moves.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/path_estimator.h"
#include "screen_test_support.h"
#include "test_util.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace satellite::screen::test {

struct PathShape {
    uint64_t bitsPerSecond = 200'000'000;
    uint64_t delayUs = 1'000; // one way
    double loss = 0.0;
    uint32_t lossBurst = 1;          // datagrams lost together
    double reorder = 0.0;            // chance that a datagram takes the detour
    uint64_t reorderUs = 500;        // how long the detour is
    uint64_t queueLimitUs = 200'000; // a datagram that would wait longer is dropped
    size_t largestDatagram = MEDIA_DATAGRAM_MAX_BYTES;
};

struct InFlight {
    uint64_t arriveUs = 0;
    uint64_t number = 0;
    Bytes inner;
};

// One direction. The bottleneck serves datagrams in order, one after another.
class SimulatedPath {
  public:
    SimulatedPath(const PathShape& shape, uint64_t seed) : shape(shape), random_{seed} {}

    void send(uint64_t nowUs, uint64_t number, Bytes inner) {
        const size_t bytes = inner.size() + MEDIA_OVERHEAD_BYTES;
        if (bytes > shape.largestDatagram) {
            recycle(std::move(inner));
            return;
        }
        if (nowUs < outageUntilUs_ && nowUs >= outageFromUs_) freeAtUs_ = outageUntilUs_;
        const uint64_t start = std::max(nowUs, freeAtUs_);
        if (start - nowUs > shape.queueLimitUs && start != outageUntilUs_) {
            recycle(std::move(inner));
            return;
        }
        serviceNs_ += bytes * 8'000'000'000ULL / shape.bitsPerSecond;
        const uint64_t serviceUs = serviceNs_ / 1000;
        serviceNs_ %= 1000;
        freeAtUs_ = start + serviceUs;
        if (lostInBurst_ > 0) {
            lostInBurst_--;
            recycle(std::move(inner));
            return;
        }
        if (chance(shape.loss / shape.lossBurst)) {
            lostInBurst_ = shape.lossBurst - 1;
            recycle(std::move(inner));
            return;
        }
        uint64_t arrive = freeAtUs_ + shape.delayUs;
        if (chance(shape.reorder)) arrive += shape.reorderUs;
        if (inFlight_.empty() || arrive >= inFlight_.back().arriveUs) {
            inFlight_.push_back({arrive, number, std::move(inner)});
        } else {
            const auto later = [](uint64_t at, const InFlight& d) { return at < d.arriveUs; };
            inFlight_.insert(std::upper_bound(inFlight_.begin(), inFlight_.end(), arrive, later),
                             {arrive, number, std::move(inner)});
        }
    }

    // Nothing gets through between the two times; what is sent meanwhile waits.
    void holdBetween(uint64_t fromUs, uint64_t untilUs) {
        outageFromUs_ = fromUs;
        outageUntilUs_ = untilUs;
    }

    // Whatever is on the way is lost.
    void dropAll() { inFlight_.clear(); }

    std::optional<InFlight> arrivedBy(uint64_t nowUs) {
        if (inFlight_.empty() || inFlight_.front().arriveUs > nowUs) return std::nullopt;
        InFlight out = std::move(inFlight_.front());
        inFlight_.pop_front();
        return out;
    }

    Bytes takeBuffer(size_t size) {
        Bytes out;
        if (!freeBuffers_.empty()) {
            out = std::move(freeBuffers_.back());
            freeBuffers_.pop_back();
        }
        out.resize(size);
        return out;
    }

    void recycle(Bytes&& buf) {
        if (freeBuffers_.size() < 2048) {
            buf.clear();
            freeBuffers_.push_back(std::move(buf));
        }
    }

    PathShape shape;

  private:
    bool chance(double probability) {
        return static_cast<double>(random_() >> 11U) * 0x1.0p-53 < probability;
    }

    satellite::test::SplitMix64 random_;
    std::deque<InFlight> inFlight_;
    std::vector<Bytes> freeBuffers_;
    uint64_t freeAtUs_ = 0;
    uint64_t serviceNs_ = 0;
    uint64_t outageFromUs_ = 0;
    uint64_t outageUntilUs_ = 0;
    uint32_t lostInBurst_ = 0;
};

class ViewerModel {
  public:
    explicit ViewerModel(uint32_t reportEveryFrames, uint32_t frameIntervalUs = 16'667)
        : reportEveryFrames_(reportEveryFrames), frameIntervalUs_(frameIntervalUs) {}

    // The viewer's stream clock starts elsewhere than the host's: nothing on the
    // lane may need the two to agree.
    static constexpr uint64_t CLOCK_AHEAD_US = 0xFFF00000ULL;
    static constexpr uint64_t LATE_AFTER_US = 1'000;
    static constexpr uint64_t REPORT_AT_LEAST_US = 100'000;

    static constexpr uint32_t WAIT_AS_ONE_LEAVES = 2;
    static constexpr uint32_t WAIT_AT_ANY_TIME = 4;
    static constexpr uint64_t BEHIND_AT_MOST_US = 100'000;
    static constexpr uint32_t HELD_AT_FIRST_AT_MOST = 3;
    static constexpr size_t DECODE_TIMES = 4;
    static constexpr uint64_t DECODE_TIME_LASTS_US = 2'000'000;

    uint64_t decodeUs = 3'000; // one picture; the next waits for it
    uint64_t startUs = 0;      // what a new decoder takes before its first picture
    bool decodes = true;       // false: frames arrive and nothing ever leaves

    // A decoder that returns a picture only once so many later frames were given. A
    // viewer that knows it does not count them as waiting; one that does not finds out.
    void holdBack(uint32_t frames, bool known) {
        if (holdsBack_ == frames && known && learnt_) return;
        holdsBack_ = frames;
        learnt_ = known;
        keepsUpWith_ = known ? frames : 0;
    }

    void onDatagram(uint64_t nowUs, uint64_t number, const Bytes& inner) {
        countPacket(nowUs, number);
        if (const auto idle = decodeIdle(inner)) {
            echo(nowUs, idle->sendTimeUs);
            sawFrame(nowUs, idle->newestFrame);
            // An IDLE follows the whole flight of the frame it names, so it is what
            // shows that the tail of that flight was lost.
            newerSeenUs_.try_emplace(idle->newestFrame, nowUs);
        }
        const auto video = decodeVideo(inner);
        if (!video) return;
        echo(nowUs, video->header.sendTimeUs);
        const uint32_t number32 = video->header.frame;
        sawFrame(nowUs, number32);
        if ((video->header.flags & VIDEO_FLAG_REPAIR) != 0) repairShards++;
        if (number32 <= droppedThrough_ || decoded_.contains(number32)) return;
        Frame& frame = frames_[number32];
        if (frame.packets == 0) {
            frame.header = video->header;
            frame.plan = video->plan;
            frame.firstArrivalUs = nowUs;
            if (!freeDataBufs_.empty()) {
                frame.dataBuf = std::move(freeDataBufs_.back());
                freeDataBufs_.pop_back();
            }
            frame.dataBuf.assign(size_t{video->plan.dataShards} * video->plan.shardBytes, 0);
            frame.dataPresent.assign(video->plan.dataShards, 0);
            frame.dataHave.assign(video->plan.blocks, 0);
            frame.parity.resize(video->plan.blocks);
        }
        frame.packets++;
        const uint32_t shard = video->header.shard;
        const uint32_t block = frame.plan.blockOf(shard);
        if (shard < frame.plan.dataShards) {
            if (frame.dataPresent[shard] == 0) {
                frame.dataPresent[shard] = 1;
                frame.dataHave[block]++;
                const auto dst = static_cast<std::ptrdiff_t>(frame.plan.offsetOf(shard));
                std::copy(video->shard.begin(), video->shard.end(), frame.dataBuf.begin() + dst);
            }
        } else if (!frame.complete) {
            Bytes bytes(video->shard.begin(), video->shard.end());
            bytes.resize(frame.plan.shardBytes, 0);
            frame.parity[block][frame.plan.rowOf(shard)] = std::move(bytes);
        }
        if (!frame.complete && isComplete(frame)) {
            frame.complete = true;
            completedSinceReport_++;
            timing_.insert(timing_.begin(), {number32, clock(frame.firstArrivalUs),
                                             saturated(nowUs - frame.firstArrivalUs),
                                             static_cast<uint16_t>(frame.packets)});
            if (timing_.size() > REPORT_MAX_TIMINGS) timing_.pop_back();
            letLeave(nowUs);
            decodeWhatCan(nowUs);
            const uint32_t every = lateNow_ ? 1 : reportEveryFrames_;
            if (completedSinceReport_ >= every) reportDue_ = true;
        }
    }

    // A report when one is due now.
    std::optional<ReportMessage> tick(uint64_t nowUs) {
        letLeave(nowUs);
        followBehind(nowUs);
        const std::optional<uint32_t> late = oldestLate(nowUs);
        if (late && *late != lastGap_) reportDue_ = true;
        lastGap_ = late.value_or(0);
        if (needKeyframe_ && !toldNeedKeyframe_) reportDue_ = true;
        toldNeedKeyframe_ = needKeyframe_;
        if (nowUs - lastReportUs_ >= REPORT_AT_LEAST_US) reportDue_ = true;
        if (!reportDue_ || accepted_ == 0) return std::nullopt;
        reportDue_ = false;
        lastReportUs_ = nowUs;
        completedSinceReport_ = 0;
        return report(nowUs, late);
    }

    void loseDecoder() {
        needKeyframe_ = true;
        decoded_.clear();
        inside_.clear();
        anyLeft_ = false;
        isNew_ = true;
        beforeGuess_.reset();
        behind_ = false;
        oneWaited_ = false;
    }

    bool hasDecoded(uint32_t frame) const { return decodedAt_.contains(frame); }
    size_t decodedCount() const { return decodedAt_.size(); }
    uint32_t newestDecoded() const { return decodedAt_.empty() ? 0 : decodedAt_.rbegin()->first; }
    std::optional<uint64_t> decodedAtUs(uint32_t frame) const {
        const auto it = decodedAt_.find(frame);
        return it == decodedAt_.end() ? std::nullopt : std::optional(it->second);
    }

    bool behind() const { return behind_; }
    // Frames in the decoder beyond what it holds when it keeps up.
    uint32_t waiting() const {
        const auto inside = static_cast<uint32_t>(inside_.size());
        return anyLeft_ && inside > keepsUpWith_ ? inside - keepsUpWith_ : 0;
    }
    uint32_t newestLeft() const { return left_.empty() ? 0 : left_.back().first; }
    // Every picture that left the decoder, and when.
    const std::vector<std::pair<uint32_t, uint64_t>>& left() const { return left_; }

    uint32_t mostWaitingAsOneLeft = 0;
    uint32_t mostInside = 0; // given to the decoder and not returned
    uint32_t repairShards = 0;
    uint32_t wrongFrames = 0; // rebuilt bytes that are not the frame that was sent
    uint64_t longestWaitUs = 0;
    GfMultiplyAdd parityKernel = gfMultiplyAddScalar;
    std::function<Bytes(const VideoHeader&)> sentFrame;
    std::function<bool(const VideoHeader&, std::span<const uint8_t>)> matchesSentFrame;

  private:
    struct Frame {
        VideoHeader header;
        ShardPlan plan;
        uint64_t firstArrivalUs = 0;
        uint32_t packets = 0;
        bool complete = false;
        Bytes dataBuf;
        std::vector<uint8_t> dataPresent;
        std::vector<uint32_t> dataHave;
        std::vector<std::map<uint32_t, Bytes>> parity;
    };

    static uint32_t clock(uint64_t nowUs) {
        return static_cast<uint32_t>((nowUs + CLOCK_AHEAD_US) & UINT32_MAX);
    }
    static uint16_t saturated(uint64_t value) {
        return static_cast<uint16_t>(std::min<uint64_t>(value, UINT16_MAX));
    }

    static bool isComplete(const Frame& frame) {
        for (uint32_t b = 0; b < frame.plan.blocks; b++) {
            const size_t have = frame.dataHave[b] + frame.parity[b].size();
            if (have < frame.plan.blockDataShards(b)) return false;
        }
        return true;
    }

    static std::pair<std::vector<uint8_t>, uint32_t> missing(const Frame& frame) {
        std::vector<uint8_t> perBlock;
        perBlock.reserve(frame.plan.blocks);
        uint32_t total = 0;
        for (uint32_t b = 0; b < frame.plan.blocks; b++) {
            const size_t have = frame.dataHave[b] + frame.parity[b].size();
            const uint32_t need = frame.plan.blockDataShards(b);
            perBlock.push_back(static_cast<uint8_t>(have < need ? need - have : 0));
            total += perBlock.back();
        }
        return {perBlock, total};
    }

    void countPacket(uint64_t nowUs, uint64_t number) {
        accepted_++;
        if (accepted_ == 1 || number > highestPacket_) {
            if (accepted_ > 1 && number > highestPacket_ + 1) {
                runs_.push_back({nowUs, number - highestPacket_ - 1});
            }
            highestPacket_ = number;
        }
        while (!runs_.empty() && nowUs - runs_.front().first > 1'000'000) {
            runs_.erase(runs_.begin());
        }
    }

    void echo(uint64_t nowUs, uint32_t sendTimeUs) {
        echoSendTimeUs_ = sendTimeUs;
        echoAtUs_ = nowUs;
        echoed_ = true;
        const uint32_t offset = clock(nowUs) - sendTimeUs;
        if (!delayZero_) delayZero_ = offset;
        const int64_t delay = clockDifference(offset, *delayZero_);
        quickest_.add(delay, nowUs);
        const auto late = static_cast<uint64_t>(
            std::max<int64_t>(delay - quickest_.value(nowUs).value_or(delay), 0));
        longestWaitUs = std::max(longestWaitUs, late);
        const uint64_t limit = std::max<uint64_t>(frameIntervalUs_, 10'000);
        if (late > limit) {
            if (!lateNow_ || nowUs >= lastReportUs_ + frameIntervalUs_) reportDue_ = true;
            lateNow_ = true;
        } else if (lateNow_) {
            lateNow_ = false;
            reportDue_ = true;
        }
    }

    void sawFrame(uint64_t nowUs, uint32_t frame) {
        for (; highestFrame_ < frame; highestFrame_++) {
            if (highestFrame_ != 0) newerSeenUs_[highestFrame_] = nowUs;
        }
    }

    std::optional<uint32_t> oldestLate(uint64_t nowUs) const {
        for (uint32_t f = std::max(droppedThrough_, newestDecodedNow_) + 1; f <= highestFrame_;
             f++) {
            const auto frame = frames_.find(f);
            if (frame != frames_.end() && frame->second.complete) continue;
            const auto seen = newerSeenUs_.find(f);
            if (seen != newerSeenUs_.end() && nowUs - seen->second >= LATE_AFTER_US) return f;
        }
        return std::nullopt;
    }

    void decodeWhatCan(uint64_t nowUs) {
        for (auto it = frames_.begin(); it != frames_.end();) {
            const uint32_t number = it->first;
            const Frame& frame = it->second;
            const bool keyframe = (frame.header.flags & VIDEO_FLAG_KEYFRAME) != 0;
            const bool canPredict = !needKeyframe_ && decoded_.contains(frame.header.refFrame);
            if (!frame.complete || !(keyframe || canPredict)) {
                ++it;
                continue;
            }
            check(frame);
            if (keyframe) needKeyframe_ = false;
            decoded_.insert(number);
            decodedAt_[number] = nowUs;
            if (decodes) give(number, nowUs);
            newestDecodedNow_ = number;
            droppedThrough_ = number;
            for (auto drop = frames_.begin(); drop != std::next(it); ++drop) {
                if (freeDataBufs_.size() < 16 && !drop->second.dataBuf.empty()) {
                    freeDataBufs_.push_back(std::move(drop->second.dataBuf));
                }
            }
            frames_.erase(frames_.begin(), std::next(it));
            it = frames_.begin();
        }
    }

    struct Inside {
        uint32_t frame = 0;
        uint64_t doneUs = 0;
    };

    void give(uint32_t frame, uint64_t nowUs) {
        freeAtUs_ = std::max(freeAtUs_, nowUs) + decodeUs + (isNew_ ? startUs : 0);
        isNew_ = false;
        inside_.push_back({frame, freeAtUs_});
        givenSinceGuess_ = true;
        mostInside = std::max(mostInside, static_cast<uint32_t>(inside_.size()));
        if (waiting() >= WAIT_AT_ANY_TIME) turnBehind(true);
    }

    void turnBehind(bool behind) {
        if (behind_ != behind) reportDue_ = true;
        behind_ = behind;
    }

    void letLeave(uint64_t nowUs) {
        while (inside_.size() > holdsBack_ && inside_[holdsBack_].doneUs <= nowUs) {
            const uint64_t atUs = std::max(leftUs_, inside_[holdsBack_].doneUs);
            if (oneWaited_) decodeTimes_.push_back({atUs, atUs - leftUs_});
            if (decodeTimes_.size() > DECODE_TIMES) decodeTimes_.pop_front();
            leftUs_ = atUs;
            left_.emplace_back(inside_.front().frame, leftUs_);
            inside_.pop_front();
            learnWhatItKeeps();
            anyLeft_ = true;
            oneWaited_ = waiting() != 0;
            if (behind_) reportDue_ = true;
            mostWaitingAsOneLeft = std::max(mostWaitingAsOneLeft, waiting());
            turnBehind(waiting() >= WAIT_AS_ONE_LEAVES);
        }
    }

    // The smallest number seen just after a picture left is what it keeps by its nature.
    void learnWhatItKeeps() {
        const auto inside = static_cast<uint32_t>(inside_.size());
        if (!learnt_) {
            learnt_ = true;
            keepsUpWith_ = std::min(inside, HELD_AT_FIRST_AT_MOST);
        }
        // It returned one with nothing new to spur it, so it was slow and the guess wrong.
        if (beforeGuess_ && !givenSinceGuess_) keepsUpWith_ = *beforeGuess_;
        keepsUpWith_ = std::min(keepsUpWith_, inside);
        if (beforeGuess_ && keepsUpWith_ <= *beforeGuess_) beforeGuess_.reset();
    }

    // A decoder that returns nothing for so long is taken to hold what it holds.
    void followBehind(uint64_t nowUs) {
        if (!behind_ || nowUs - leftUs_ <= BEHIND_AT_MOST_US) return;
        if (!beforeGuess_) beforeGuess_ = keepsUpWith_;
        keepsUpWith_ = static_cast<uint32_t>(inside_.size());
        givenSinceGuess_ = false;
        turnBehind(false);
    }

    // The mean of the last times one picture took, in the report's unit; 0: none.
    uint16_t decode10us(uint64_t nowUs) const {
        uint64_t sum = 0;
        uint64_t count = 0;
        for (const auto& [atUs, tookUs] : decodeTimes_) {
            if (nowUs - atUs > DECODE_TIME_LASTS_US) continue;
            sum += tookUs;
            count++;
        }
        return count == 0 ? uint16_t{0} : saturated(sum / count / 10);
    }

    void check(const Frame& frame) {
        if (!matchesSentFrame && !sentFrame) return;
        const auto verify = [&](std::span<const uint8_t> actual) {
            if (matchesSentFrame) {
                if (!matchesSentFrame(frame.header, actual)) wrongFrames++;
                return;
            }
            const Bytes expected = sentFrame(frame.header);
            if (expected.size() != actual.size() ||
                !std::equal(expected.begin(), expected.end(), actual.begin())) {
                wrongFrames++;
            }
        };
        bool allData = true;
        for (uint32_t b = 0; b < frame.plan.blocks; b++) {
            if (frame.dataHave[b] < frame.plan.blockDataShards(b)) {
                allData = false;
                break;
            }
        }
        if (allData) {
            verify(std::span<const uint8_t>(frame.dataBuf.data(), frame.plan.frameBytes));
            return;
        }
        checkOut_.assign(frame.dataBuf.begin(), frame.dataBuf.end());
        for (uint32_t b = 0; b < frame.plan.blocks; b++) {
            const uint32_t blockShards = frame.plan.blockDataShards(b);
            if (frame.dataHave[b] == blockShards) continue;
            std::map<uint32_t, Bytes> dataMap;
            for (uint32_t p = 0; p < blockShards; p++) {
                const uint32_t s = frame.plan.dataShardAt(b, p);
                if (frame.dataPresent[s] == 0) continue;
                const auto begin =
                    frame.dataBuf.begin() + static_cast<std::ptrdiff_t>(frame.plan.offsetOf(s));
                dataMap.emplace(p, Bytes(begin, begin + frame.plan.shardBytes));
            }
            const auto block = rebuildBlock(blockShards, frame.plan.shardBytes, dataMap,
                                            frame.parity[b], parityKernel);
            if (!block) {
                wrongFrames++;
                return;
            }
            for (uint32_t p = 0; p < block->size(); p++) {
                std::copy((*block)[p].begin(), (*block)[p].end(),
                          checkOut_.begin() + frame.plan.offsetOf(frame.plan.dataShardAt(b, p)));
            }
        }
        verify(std::span<const uint8_t>(checkOut_.data(), frame.plan.frameBytes));
    }

    ReportMessage report(uint64_t nowUs, const std::optional<uint32_t>& late) {
        ReportMessage out;
        out.ackFrame = newestLeft();
        for (const auto& [frame, at] : left_) {
            const uint32_t back = out.ackFrame - frame;
            if (back >= 1 && back <= 32) out.ackMask |= 1U << (back - 1);
        }
        out.behind = behind_;
        out.highestFrame = highestFrame_;
        out.highestPacket = static_cast<uint32_t>(highestPacket_ & UINT32_MAX);
        out.receivedPackets = accepted_;
        out.echoSendTimeUs = echoSendTimeUs_;
        // Nothing that carries a time arrived yet: the field's end says so.
        out.echoArrivalUs = echoed_ ? clock(echoAtUs_) : 0;
        out.holdUs = echoed_ ? saturated(nowUs - echoAtUs_) : REPORT_FIELD_SATURATED;
        uint64_t longest = 0;
        for (const auto& run : runs_) longest = std::max(longest, run.second);
        out.maxLossRun = saturated(longest);
        out.pipelineUs = saturated(decodeUs);
        out.decode10us = decode10us(nowUs);
        out.timingCount = static_cast<uint8_t>(timing_.size());
        std::copy(timing_.begin(), timing_.end(), out.timing.begin());
        out.needKeyframe = needKeyframe_;
        if (late) {
            out.gap = true;
            out.gapFrame = *late;
            const auto frame = frames_.find(*late);
            if (frame != frames_.end()) {
                const std::vector<uint8_t> needed = missing(frame->second).first;
                out.neededCount = static_cast<uint8_t>(needed.size());
                std::copy(needed.begin(), needed.end(), out.needed.begin());
            }
        }
        return out;
    }

    uint32_t reportEveryFrames_;
    uint32_t frameIntervalUs_;
    WindowedMinimum quickest_;
    std::optional<uint32_t> delayZero_;
    bool lateNow_ = false;
    std::map<uint32_t, Frame> frames_; // neither decoded nor dropped
    std::set<uint32_t> decoded_;       // what the decoder can still predict from
    std::map<uint32_t, uint64_t> decodedAt_;
    std::map<uint32_t, uint64_t> newerSeenUs_;
    std::vector<FrameTiming> timing_;
    std::vector<std::pair<uint64_t, uint64_t>> runs_;
    uint64_t highestPacket_ = 0;
    uint64_t lastReportUs_ = 0;
    uint64_t echoAtUs_ = 0;
    uint32_t echoSendTimeUs_ = 0;
    uint32_t accepted_ = 0;
    uint32_t highestFrame_ = 0;
    uint32_t droppedThrough_ = 0;
    uint32_t newestDecodedNow_ = 0;
    uint32_t completedSinceReport_ = 0;
    uint32_t lastGap_ = 0;
    bool needKeyframe_ = true;
    bool toldNeedKeyframe_ = false;
    bool reportDue_ = false;
    bool echoed_ = false;

    std::deque<Inside> inside_; // the decoder: given and not returned
    std::vector<std::pair<uint32_t, uint64_t>> left_;
    uint64_t freeAtUs_ = 0;
    uint64_t leftUs_ = 0;
    uint32_t holdsBack_ = 0;
    uint32_t keepsUpWith_ = 0;
    std::optional<uint32_t> beforeGuess_; // what it kept, while a guess stands for it
    std::deque<std::pair<uint64_t, uint64_t>> decodeTimes_; // when, and how long
    bool learnt_ = false;
    bool givenSinceGuess_ = false;
    bool oneWaited_ = false; // as the last picture left
    bool anyLeft_ = false;
    bool isNew_ = true;
    bool behind_ = false;
    std::vector<Bytes> freeDataBufs_;
    Bytes checkOut_;
};

} // namespace satellite::screen::test
