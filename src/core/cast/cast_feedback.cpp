// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/cast_feedback.h"

#include "core/bits.h"

#include <algorithm>
#include <limits>

namespace satellite::cast {

namespace {

constexpr uint32_t BUFFER_BEHIND_MIN_US = 45'000;
constexpr uint64_t MAX_DRAIN_PAUSE_US = 200'000;
constexpr uint32_t US_PER_SECOND = 1'000'000;

uint32_t low32(uint64_t value) noexcept { return static_cast<uint32_t>(value & UINT32_MAX); }

uint32_t unwrap16(uint16_t seq, uint32_t& highest, bool& started) noexcept {
    if (!started) {
        started = true;
        highest = seq;
        return highest;
    }
    const auto delta = static_cast<int16_t>(seq - static_cast<uint16_t>(highest & 0xFFFFU));
    const uint32_t extended = highest + static_cast<uint32_t>(static_cast<int32_t>(delta));
    if (delta > 0) highest = extended;
    return extended;
}

} // namespace

std::optional<screen::VideoParams> pickCastVideo(std::optional<ReceiverStatus::Size> display,
                                                 const screen::HostScreen& host) noexcept {
    screen::ViewerDescriptor tv;
    tv.videoCount = 1;
    tv.video[0] = {screen::VideoCodec::H264, CAST_MAX_WIDTH, CAST_MAX_HEIGHT, CAST_MAX_FPS};
    tv.displayWidth =
        display && display->width > 0 ? std::min(display->width, CAST_MAX_WIDTH) : CAST_MAX_WIDTH;
    tv.displayHeight = display && display->height > 0 ? std::min(display->height, CAST_MAX_HEIGHT)
                                                      : CAST_MAX_HEIGHT;
    tv.displayRefreshHz = display && display->maxRefreshRateHz > 0
                              ? std::min(display->maxRefreshRateHz, CAST_MAX_FPS)
                              : CAST_MAX_FPS;
    return screen::pickVideo(tv, host);
}

uint32_t CastFeedbackAdapter::unwrapTxTwcc(uint16_t seq) noexcept {
    return unwrap16(seq, txExtHigh_, txStarted_);
}

uint32_t CastFeedbackAdapter::unwrapRxTwcc(uint16_t seq) noexcept {
    return unwrap16(seq, rxExtHigh_, rxStarted_);
}

void CastFeedbackAdapter::onPacketSent(uint16_t twccSeq, uint32_t frame, bool isVideo,
                                       uint32_t datagramBytes, uint64_t sendUs,
                                       bool isRetransmit) noexcept {
    const uint32_t ext = unwrapTxTwcc(twccSeq);
    packets_[ext % TWCC_RING] = {ext, isRetransmit ? 0U : frame, sendUs, datagramBytes, isVideo,
                                 true};
}

void CastFeedbackAdapter::onFrameFinished(uint32_t frame, uint32_t packetCount,
                                          uint16_t lastTwccSeq, bool isKeyframe,
                                          uint64_t sendUs) noexcept {
    const uint32_t extLast = txStarted_ ? unwrapTxTwcc(lastTwccSeq) : lastTwccSeq;
    FrameTrack& track = frames_[frame % FRAME_RING];
    track = {};
    track.frame = frame;
    track.totalPackets = packetCount;
    track.maxExtTwccSeq = extLast;
    highestSentFrame_ = std::max(highestSentFrame_, frame);
    lastFrameSentUs_ = sendUs;
    anyFrameSent_ = true;
    awaitingFeedback_ = true;
    if (isKeyframe) pendingKeyframe_ = false;
}

void CastFeedbackAdapter::onReceiverMetrics(const ReceiverPaceReading& reading, uint32_t sentFps,
                                            uint64_t nowUs,
                                            screen::FrameSchedule& schedule) noexcept {
    if (reading.generation == 0 || reading.generation == lastMetricsGen_) return;
    lastMetricsGen_ = reading.generation;

    const bool droppedMore = reading.framesDropped > lastDroppedFrames_;
    lastDroppedFrames_ = reading.framesDropped;

    // A receiver is behind when its decode time exceeds the current ordered interval, its
    // jitter buffer grows past 2.5 frame intervals (at least 45 ms), or its decoded FPS
    // stays well below what we are actively sending while dropping frames.
    const uint32_t currentIntervalUs = schedule.pace().intervalUs();
    const uint32_t bufferLimitUs =
        std::max<uint32_t>(frameIntervalUs_ * 5U / 2U, BUFFER_BEHIND_MIN_US);
    const bool slowDecode = reading.decodeUs > currentIntervalUs;
    const bool growingBuffer = reading.bufferUs > bufferLimitUs;
    const bool lowFps =
        sentFps >= 10U && reading.fpsMilli > 0U && reading.fpsMilli < sentFps * 800U;
    const bool behindNow = slowDecode || growingBuffer || (lowFps && droppedMore);

    uint32_t effectiveUs = reading.decodeUs;
    if (lowFps && reading.fpsMilli > 0U) {
        const uint32_t fromFpsUs = static_cast<uint32_t>(
            std::min<uint64_t>(uint64_t{US_PER_SECOND} * 1000ULL / reading.fpsMilli, UINT32_MAX));
        effectiveUs = std::max(effectiveUs, fromFpsUs);
    }
    if (growingBuffer && effectiveUs <= currentIntervalUs) {
        // Step down cleanly when the buffer grows even if per-frame decodeMs wasn't reported.
        effectiveUs = currentIntervalUs + currentIntervalUs / 4U;
    }
    const uint32_t in10us = effectiveUs / 10U;
    decoderDecode10us_ =
        static_cast<uint16_t>(std::min<uint32_t>(in10us, screen::REPORT_FIELD_SATURATED));

    if (behindNow) {
        // Pulse ViewerPace::behind briefly (bounded by <= 200 ms) so the receiver drains
        // backlog and then locks into a slower ordered interval without stalling.
        schedule.pace().onReport(true, decoderDecode10us_, nowUs);
        const uint64_t drainUs = std::min<uint64_t>(reading.bufferUs, MAX_DRAIN_PAUSE_US);
        if (drainUs == 0) {
            draining_ = false;
            schedule.pace().onReport(false, decoderDecode10us_, nowUs);
        } else {
            draining_ = true;
            drainUntilUs_ = nowUs + drainUs;
        }
    }
}

void CastFeedbackAdapter::onRtcp(const RtcpInbound& rtcp, uint64_t nowUs, uint64_t nowNtp,
                                 screen::FrameSchedule& schedule) noexcept {
    bool hasReport = false;
    screen::ReportMessage report;
    report.holdUs = screen::REPORT_FIELD_SATURATED;
    if (draining_ && nowUs >= drainUntilUs_) { draining_ = false; }
    report.behind = draining_;
    report.decode10us = decoderDecode10us_;

    // 1. Round trip from RTCP Receiver Report LSR/DLSR.
    std::optional<uint32_t> rrRtt;
    for (size_t i = 0; i < rtcp.reportCount; ++i) {
        const RtcpReportBlock& blk = rtcp.reports[i];
        if (blk.mediaSsrc != videoSsrc_) continue;
        hasReport = true;
        if (const std::optional<uint32_t> rtt = rttFromReportBlockUs(nowNtp, blk.lsr, blk.dlsr)) {
            rrRtt = rtt;
            if (!rrBaselineRtt_) rrBaselineRtt_ = rtt;
        }
    }

    // 2. PLI and FIR keyframe requests (edge-triggered on WebRTC; kept sticky until sent).
    if (rtcp.pli && (rtcp.pliMediaSsrc == 0U || rtcp.pliMediaSsrc == videoSsrc_)) {
        pendingKeyframe_ = true;
        schedule.controller().requestKeyframe();
        hasReport = true;
    }
    if (rtcp.fir && (rtcp.firMediaSsrc == 0U || rtcp.firMediaSsrc == videoSsrc_)) {
        if (!hasFirSeq_ || rtcp.firSeqNr != lastFirSeq_) {
            hasFirSeq_ = true;
            lastFirSeq_ = rtcp.firSeqNr;
            pendingKeyframe_ = true;
            schedule.controller().requestKeyframe();
            hasReport = true;
        }
    }
    report.needKeyframe = pendingKeyframe_;

    // 3. Transport-wide congestion control feedback: arrival timestamps, flight spans and loss.
    bool hasTwccSample = false;
    uint32_t newestTwccExt = 0;
    uint64_t newestTwccSendUs = 0;
    int64_t newestTwccArrivalUs = 0;
    if (rtcp.twcc.present && rtcp.twcc.count > 0) {
        hasReport = true;
        uint32_t maxLossRun = 0;
        uint32_t currentLossRun = 0;
        std::array<uint32_t, screen::REPORT_MAX_TIMINGS> completedFrames{};
        size_t completedCount = 0;

        for (size_t i = 0; i < rtcp.twcc.count; ++i) {
            const TwccPacketStatus& pkt = rtcp.twcc.packets[i];
            const uint32_t ext = unwrapRxTwcc(pkt.seq);
            if (!pkt.received) {
                currentLossRun++;
                maxLossRun = std::max(maxLossRun, currentLossRun);
                continue;
            }
            currentLossRun = 0;
            rxTotalReceived_++;

            const SentPacket& sent = packets_[ext % TWCC_RING];
            if (!sent.valid || sent.extTwccSeq != ext) continue;

            if (!twccClockShift_) {
                if (!rrBaselineRtt_) twccCameFirst_ = true;
                const uint32_t rawOffset =
                    low32(static_cast<uint64_t>(pkt.arrivalUs)) - low32(sent.sendUs);
                twccClockShift_ = rawOffset - rrBaselineRtt_.value_or(0U);
            }
            if (!hasTwccSample || static_cast<int32_t>(ext - newestTwccExt) > 0) {
                hasTwccSample = true;
                newestTwccExt = ext;
                newestTwccSendUs = sent.sendUs;
                newestTwccArrivalUs = pkt.arrivalUs;
            }

            if (!sent.isVideo || sent.frame == 0U) continue;
            FrameTrack& track = frames_[sent.frame % FRAME_RING];
            if (track.frame != sent.frame) continue;
            track.receivedPackets++;
            if (!track.hasArrival) {
                track.hasArrival = true;
                track.firstArrivalUs = pkt.arrivalUs;
                track.lastArrivalUs = pkt.arrivalUs;
            } else {
                track.firstArrivalUs = std::min(track.firstArrivalUs, pkt.arrivalUs);
                track.lastArrivalUs = std::max(track.lastArrivalUs, pkt.arrivalUs);
            }
            if (!track.timed && track.totalPackets > 0 &&
                track.receivedPackets >= track.totalPackets) {
                track.timed = true;
                highestAckedFrame_ = std::max(highestAckedFrame_, track.frame);
                if (completedCount < completedFrames.size()) {
                    completedFrames[completedCount++] = track.frame;
                } else {
                    std::move(completedFrames.begin() + 1, completedFrames.end(),
                              completedFrames.begin());
                    completedFrames.back() = track.frame;
                }
            }
        }

        // ReportMessage::timing is newest-first (matches SendController::readTimings).
        const uint32_t arrivalShift = twccClockShift_.value_or(0U);
        for (size_t i = completedCount; i-- > 0;) {
            const FrameTrack& track = frames_[completedFrames[i] % FRAME_RING];
            const int64_t span = std::max<int64_t>(track.lastArrivalUs - track.firstArrivalUs, 0);
            screen::FrameTiming& dst = report.timing[report.timingCount++];
            dst.frame = track.frame;
            dst.firstArrivalUs = low32(static_cast<uint64_t>(track.firstArrivalUs)) - arrivalShift;
            dst.spanUs =
                static_cast<uint16_t>(std::min<int64_t>(span, screen::REPORT_FIELD_SATURATED));
            dst.packets =
                static_cast<uint16_t>(std::min<uint32_t>(track.receivedPackets, UINT16_MAX));
        }

        report.maxLossRun =
            static_cast<uint16_t>(std::min<uint32_t>(maxLossRun, screen::REPORT_FIELD_SATURATED));
        // Once TWCC covers the newest packet sent, we are caught up with the path.
        if (!txStarted_ || static_cast<int32_t>(rxExtHigh_ - txExtHigh_) >= 0) {
            awaitingFeedback_ = false;
        }
    }

    if (!hasReport) return;

    // Populate echo timing in one shared clock domain so PathEstimator measures exact
    // RR RTT while PathWait tracks wrap-safe queuing delay from both TWCC and RR.
    if (rrRtt) {
        report.echoSendTimeUs = low32(nowUs) - *rrRtt;
        report.holdUs = 0;
        if (hasTwccSample) {
            const uint32_t normArrival =
                low32(static_cast<uint64_t>(newestTwccArrivalUs)) - *twccClockShift_;
            const uint32_t twccOffset = normArrival - low32(newestTwccSendUs);
            report.echoArrivalUs = report.echoSendTimeUs + twccOffset;
        } else {
            const uint32_t rrOffset = twccCameFirst_ ? (*rrRtt - *rrBaselineRtt_) : *rrRtt;
            report.echoArrivalUs = report.echoSendTimeUs + rrOffset;
        }
    } else if (hasTwccSample) {
        const uint32_t normArrival =
            low32(static_cast<uint64_t>(newestTwccArrivalUs)) - *twccClockShift_;
        report.echoSendTimeUs = low32(newestTwccSendUs);
        report.echoArrivalUs = normArrival;
        // Leave holdUs saturated so TWCC-only packets drive PathWait without feeding
        // unknown receiver feedback-batching delay into PathEstimator::readRoundTrip.
        if (report.echoArrivalUs == 0U) {
            report.echoArrivalUs = 1U;
            report.echoSendTimeUs += 1U;
        }
    }

    report.highestPacket = rxStarted_ ? rxExtHigh_ : 0U;
    report.receivedPackets = rxTotalReceived_;
    report.ackFrame = highestAckedFrame_;
    report.highestFrame = highestSentFrame_;
    // No parity repair returned because SendLimits::parityEnabled is false.
    const auto unusedRepair = schedule.onReport(report, ++reportSeq_, nowUs);
    if (unusedRepair.has_value()) awaitingFeedback_ = false;
}

screen::FrameSchedule::Due CastFeedbackAdapter::nextDue(screen::FrameSchedule& schedule,
                                                        uint32_t datagramLimit, bool blocked,
                                                        uint64_t nowUs) noexcept {
    if (draining_ && nowUs >= drainUntilUs_) {
        draining_ = false;
        schedule.pace().onReport(false, decoderDecode10us_, nowUs);
    }

    // On a still screen with all prior packets already acknowledged, no TWCC arrives while
    // we send nothing; refresh the watch before ordering the next motion or 1 Hz keepalive
    // frame so ReportWatch only stops ordering when sent packets go unacknowledged.
    if (anyFrameSent_ && !awaitingFeedback_ &&
        schedule.watch().stopped(nowUs, schedule.controller().roundTripUs())) {
        schedule.start(nowUs, schedule.controller().roundTripUs().value_or(0));
    }

    screen::FrameSchedule::Due due = schedule.due(datagramLimit, blocked, nowUs);
    if (draining_) {
        due.askAgainUs = due.askAgainUs ? std::min(*due.askAgainUs, drainUntilUs_) : drainUntilUs_;
    }
    if (due.order.kind == screen::FrameKind::Skip) return due;

    if (anyFrameSent_ && !blocked && due.order.kind == screen::FrameKind::Predicted) {
        const uint64_t keepaliveAt = lastFrameSentUs_ + CAST_KEEPALIVE_US;
        if (nowUs >= keepaliveAt) {
            due.order.kind = screen::FrameKind::Again;
        } else {
            due.askAgainUs = due.askAgainUs ? std::min(*due.askAgainUs, keepaliveAt) : keepaliveAt;
        }
    }
    return due;
}

} // namespace satellite::cast
