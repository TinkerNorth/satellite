// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_rtp_sender.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr double MILLION = 1'000'000.0;
constexpr uint32_t SECOND_US = 1'000'000;
constexpr uint32_t CAST_INITIAL_RTT_US = 20'000;

} // namespace

void SenderBatch::flush() noexcept {
    size_t done = 0;
    std::optional<Clock::time_point> giveUpAt;
    while (done < batched_) {
        const auto rest = std::span(batch_).subspan(done, batched_ - done);
        const SendOutcome outcome = socket_.send(rest);
        done += outcome.taken;
        if (outcome.taken != 0) stuck_ = false;
        count(counters_.datagramsSent, outcome.taken - outcome.failed);
        count(counters_.datagramsNotSent, outcome.failed);
        if (!outcome.full) continue;
        const auto now = Clock::now();
        if (outcome.taken != 0 || !giveUpAt) giveUpAt = now + NO_ROOM_LIMIT;
        if (stuck_ || now >= *giveUpAt) {
            stuck_ = true;
            count(counters_.datagramsNotSent, batched_ - done);
            break;
        }
        socket_.waitForRoom(
            std::chrono::duration_cast<std::chrono::microseconds>(*giveUpAt - now));
    }
    batched_ = 0;
}

void CastRtpSender::hearRtcp(CastLane& lane, const LaneInbound& in) noexcept {
    CastSendState& send = lane.send.get();
    if (lane.lost.load(std::memory_order_relaxed)) return;
    count(host_.counters.reportsReceived);
    if (in.rtcp.bye) {
        lane.lost.store(true, std::memory_order_release);
        if (host_.changed.wake != nullptr) host_.changed.wake(host_.changed.target);
        return;
    }

    const uint64_t nowUs = lane.clockUs(in.arrivedAt);
    const uint64_t nowNtp = cast::unixUsToNtp(lane.ntpEpochAtStartUs + nowUs);

    // Answer NACKs from the recent-packet ring: resend protected SRTP verbatim (RFC 7714 §9.1).
    const MediaAddress to = lane.nominated.load(std::memory_order_acquire);
    if (to.port != 0 && in.rtcp.nackCount > 0 &&
        (in.rtcp.nackMediaSsrc == 0U || in.rtcp.nackMediaSsrc == lane.videoSsrc)) {
        const uint32_t rttUs =
            send.schedule.controller().roundTripUs().value_or(CAST_INITIAL_RTT_US);
        const uint64_t maxAgeUs = std::clamp<uint64_t>(uint64_t{rttUs} * 3ULL, CAST_NACK_MIN_AGE_US,
                                                       CAST_NACK_MAX_AGE_US);
        for (size_t i = 0; i < in.rtcp.nackCount; ++i) {
            const uint16_t seq = in.rtcp.nackSeqs[i];
            CastSendState::RetransmitSlot& slot =
                send.retransmit[seq % CastSendState::RETRANSMIT_RING];
            if (!slot.valid || slot.rtpSeq != seq || slot.retransmitted) continue;
            if (nowUs > slot.sentAtUs && nowUs - slot.sentAtUs > maxAgeUs) continue;
            slot.retransmitted = true;

            std::span<uint8_t> outBuf = host_.batch.currentBuffer();
            if (slot.sealedLen == 0 || slot.sealedLen > outBuf.size()) continue;
            std::copy_n(slot.sealed.begin(), slot.sealedLen, outBuf.begin());
            count(host_.counters.repairShardsSent);
            host_.batch.commitCurrent(to, slot.sealedLen, &lane);
        }
    }

    send.feedback.onRtcp(in.rtcp, nowUs, nowNtp, send.schedule);
}

void CastRtpSender::turn(CastLane& lane) noexcept {
    CastSendState& send = lane.send.get();
    sendDtls(lane);

    const uint64_t nowUs = lane.clockUs(Clock::now());
    const uint64_t lastStun = lane.lastStunUs.load(std::memory_order_acquire);
    if (lastStun != 0 && nowUs > lastStun &&
        nowUs - lastStun >= cast::IceLite::CONSENT_TIMEOUT_US) {
        if (!lane.lost.exchange(true, std::memory_order_release)) {
            if (host_.changed.wake != nullptr) host_.changed.wake(host_.changed.target);
        }
    }

    net::SrtpSession* sealer = lane.srtpSealer.load(std::memory_order_seq_cst);
    const MediaAddress to = lane.nominated.load(std::memory_order_acquire);
    send.askAgainUs.reset();
    if (sealer != nullptr && to.port != 0 && !lane.lost.load(std::memory_order_relaxed)) {
        obey(lane, nowUs);
        sendSr(lane, *sealer, to, nowUs);
        sendSound(lane, *sealer, to);
        if (LanePicture* picture = lane.picture.load(std::memory_order_seq_cst)) {
            if (picture->serial == send.pictureSerial) {
                continueFlight(lane, *picture, to);
                answerPicture(lane, *picture, *sealer, to);
                orderPicture(lane, *picture);
            }
        }
    }
    host_.batch.flush();
    publishStatus(lane);
}

void CastRtpSender::obey(CastLane& lane, uint64_t nowUs) noexcept {
    CastSendState& send = lane.send.get();
    LanePicture* picture = lane.picture.load(std::memory_order_seq_cst);
    const uint32_t serial = picture != nullptr ? picture->serial : 0;
    if (serial != send.pictureSerial) {
        send.pictureSerial = serial;
        send.pacedFlight.reset();
        send.orderedFrame = 0;
        send.flightBytes = 0;
        if (picture != nullptr) {
            SendLimits limits = picture->limits;
            if (send.mediaStarted) {
                const uint64_t prevBps = send.schedule.controller().bitsPerSecond();
                if (prevBps > 0ULL) {
                    limits.bitrate.startBps =
                        std::clamp(prevBps, limits.bitrate.floorBps, limits.bitrate.capBps);
                }
                send.schedule = FrameSchedule(limits, send.lastFrame, send.schedule.watch());
                send.feedback.updateFrameInterval(limits.bitrate.frameIntervalUs);
            } else {
                ReportWatch freshWatch;
                freshWatch.start(nowUs, CAST_INITIAL_RTT_US);
                send.schedule = FrameSchedule(limits, send.lastFrame, freshWatch);
                send.feedback =
                    cast::CastFeedbackAdapter(lane.videoSsrc, limits.bitrate.frameIntervalUs);
                send.mediaStarted = true;
            }
            send.tuningGen = 0;
        }
    } else if (!send.mediaStarted) {
        send.schedule.start(nowUs, CAST_INITIAL_RTT_US);
        send.mediaStarted = true;
    }

    const uint32_t tuneGen = lane.tuningGen.load(std::memory_order_acquire);
    if (tuneGen != send.tuningGen) {
        send.tuningGen = tuneGen;
        const uint64_t packed = lane.rateTuningPacked.load(std::memory_order_acquire);
        send.schedule.setRateTuning(LanePicture::unpackUserCapBps(packed),
                                    LanePicture::unpackPacingMode(packed));
    }

    const uint32_t gen = lane.metrics.generation.load(std::memory_order_acquire);
    if (gen != 0 && gen != send.lastMetricsGen) {
        send.lastMetricsGen = gen;
        cast::ReceiverPaceReading reading;
        reading.decodeUs = lane.metrics.decodeUs.load(std::memory_order_relaxed);
        reading.bufferUs = lane.metrics.bufferUs.load(std::memory_order_relaxed);
        reading.fpsMilli = lane.metrics.fpsMilli.load(std::memory_order_relaxed);
        reading.framesDropped = lane.metrics.framesDropped.load(std::memory_order_relaxed);
        reading.generation = gen;
        const uint32_t sentFps = lane.status.sentFrames.inLastSecond(nowUs);
        send.feedback.onReceiverMetrics(reading, sentFps, nowUs, send.schedule);
    }
}

void CastRtpSender::publishStatus(CastLane& lane) noexcept {
    const CastSendState& send = lane.send.get();
    const uint64_t nowUs = lane.clockUs(Clock::now());
    lane.status.bitsPerSecond.store(
        send.pictureSerial != 0 ? send.schedule.controller().bitsPerSecond() : 0,
        std::memory_order_relaxed);
    lane.status.roundTripUs.store(send.schedule.controller().roundTripUs().value_or(0),
                                  std::memory_order_relaxed);
    lane.status.lossPerMillion.store(
        static_cast<uint32_t>(send.schedule.controller().lossRate(nowUs) * MILLION),
        std::memory_order_relaxed);
    lane.status.lossMeasured.store(send.schedule.controller().lossMeasured(nowUs),
                                   std::memory_order_relaxed);
    const ViewerPace& pace = send.schedule.pace();
    const uint32_t intervalUs = pace.intervalUs();
    lane.status.orderedFps.store(send.pictureSerial != 0 ? (SECOND_US + intervalUs / 2) / intervalUs
                                                         : 0,
                                 std::memory_order_relaxed);
    lane.status.behind.store(send.pictureSerial != 0 && pace.slowed(), std::memory_order_relaxed);
}

void CastRtpSender::sendDtls(CastLane& lane) noexcept {
    const MediaAddress to = lane.nominated.load(std::memory_order_acquire);
    while (const DtlsDatagram* pkt = lane.dtlsOutbound.front()) {
        if (to.port != 0 && pkt->size > 0 && pkt->size <= MEDIA_DATAGRAM_MAX_BYTES) {
            host_.batch.addRaw(to, pkt->span(), &lane);
        }
        lane.dtlsOutbound.release();
    }
    host_.batch.flush();
}

void CastRtpSender::sendSr(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to,
                           uint64_t nowUs) noexcept {
    CastSendState& send = lane.send.get();
    if (send.lastSrUs != 0 && nowUs < send.lastSrUs + CAST_SR_INTERVAL_US) return;
    send.lastSrUs = nowUs;

    const auto emitSr = [&](uint32_t ssrc, uint32_t rtpTs, uint32_t pkts, uint32_t octets,
                            std::string_view trackCname) {
        std::span<uint8_t> outBuf = host_.batch.currentBuffer();
        cast::SenderReportInfo info;
        info.ssrc = ssrc;
        info.ntpTime = cast::unixUsToNtp(lane.ntpEpochAtStartUs + nowUs);
        info.rtpTimestamp = rtpTs;
        info.packetCount = pkts;
        info.octetCount = octets;
        info.cname = trackCname;
        const size_t plainLen = cast::encodeSenderReportWithSdes(
            info, outBuf.first(outBuf.size() - net::SrtpSession::MAX_SRTCP_OVERHEAD_BYTES));
        if (plainLen == 0) return;
        const size_t sealedLen = sealer.protectRtcp(outBuf, plainLen);
        if (sealedLen == 0) return;
        host_.batch.commitCurrent(to, sealedLen, &lane);
    };

    emitSr(lane.videoSsrc, send.videoPkt.rtpTimestampFor(nowUs), send.videoPkt.packetsSent(),
           send.videoPkt.octetsSent(), lane.videoCname);
    if (lane.hasAudio && send.hasAudioSent) {
        emitSr(lane.audioSsrc, send.audioPkt.rtpTimestampFor(nowUs), send.audioPkt.packetsSent(),
               send.audioPkt.octetsSent(), lane.audioCname);
    }
}

void CastRtpSender::sendSound(CastLane& lane, net::SrtpSession& sealer,
                              const MediaAddress& to) noexcept {
    const auto silenceFrame = cast::OpusRtpPacketizer::silenceFrameForPtime(lane.audioPtimeMs);
    CastSendState& send = lane.send.get();
    const bool wanted = lane.hasAudio && lane.soundOn.load(std::memory_order_seq_cst);
    const auto emitAudioPacket = [&](std::span<const uint8_t> payload, uint64_t captureUs,
                                     uint64_t nowUs, bool talkspurt) noexcept {
        std::span<uint8_t> outBuf = host_.batch.currentBuffer();
        const uint16_t twccBefore = send.twccSeq;
        const size_t plainLen = send.audioPkt.packetize(
            payload, captureUs, talkspurt, send.twccSeq,
            outBuf.first(outBuf.size() - net::SrtpSession::MAX_SRTP_OVERHEAD_BYTES));
        if (plainLen == 0) return;
        const size_t sealedLen = sealer.protectRtp(outBuf, plainLen);
        if (sealedLen == 0) {
            count(host_.counters.datagramsNotSent);
            return;
        }
        send.feedback.onPacketSent(twccBefore, 0, false, static_cast<uint32_t>(sealedLen), nowUs);
        send.hasAudioSent = true;
        send.lastAudioSendUs = nowUs;
        count(host_.counters.soundPacketsSent);
        host_.batch.commitCurrent(to, sealedLen, &lane);
    };

    if (wanted) {
        send.prevSoundOn = true;
        send.silenceTailRemaining = 0;
    } else if (send.prevSoundOn) {
        send.prevSoundOn = false;
        if (lane.hasAudio && send.hasAudioSent) {
            send.silenceTailRemaining =
                cast::OpusRtpPacketizer::silenceTailCountForPtime(lane.audioPtimeMs);
        }
    }

    while (const SoundPacket* packet = lane.sound.front()) {
        if (wanted) {
            const uint64_t nowUs = lane.clockUs(Clock::now());
            const uint64_t captureUs = lane.clockUs(packet->capturedAt);
            const bool talkspurt =
                !send.hasAudioSent ||
                (nowUs > send.lastAudioSendUs + uint64_t{lane.audioPtimeMs} * 2500ULL);
            emitAudioPacket(packet->packet(), captureUs, nowUs, talkspurt);
        }
        lane.sound.release();
    }

    if (!wanted && lane.hasAudio && send.silenceTailRemaining > 0) {
        const uint64_t nowUs = lane.clockUs(Clock::now());
        const uint64_t ptimeUs = uint64_t{std::max<uint32_t>(lane.audioPtimeMs, 5U)} * 1000ULL;
        if (send.lastAudioSendUs == 0 || nowUs >= send.lastAudioSendUs + ptimeUs) {
            emitAudioPacket(silenceFrame, nowUs, nowUs, false);
            send.silenceTailRemaining--;
        }
        if (send.silenceTailRemaining > 0) {
            const uint64_t nextDue = send.lastAudioSendUs + ptimeUs;
            send.askAgainUs = send.askAgainUs ? std::min(*send.askAgainUs, nextDue) : nextDue;
        }
    }
    host_.batch.flush();
}

void CastRtpSender::answerPicture(CastLane& lane, LanePicture& picture, net::SrtpSession& sealer,
                                  const MediaAddress& to) noexcept {
    CastSendState& send = lane.send.get();
    if (send.pacedFlight) return;
    switch (picture.link.answer()) {
    case PictureLink::Answer::None:
        return;
    case PictureLink::Answer::Cannot:
        send.orderedFrame = 0;
        send.schedule.controller().restart();
        return;
    case PictureLink::Answer::TooLarge:
        refuse(lane, picture, SendController::Refused::TooLarge);
        return;
    case PictureLink::Answer::Empty:
        refuse(lane, picture, SendController::Refused::Empty);
        return;
    case PictureLink::Answer::LeftOut:
        leaveOut(lane, picture);
        return;
    case PictureLink::Answer::Picture:
        break;
    }
    const PictureRing::Cell* cell = picture.link.ring().next();
    if (cell == nullptr) return;
    lane.status.captureUs.store(cell->captureWaitUs, std::memory_order_relaxed);
    lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
    lane.status.hdr10.store(cell->hdr10, std::memory_order_relaxed);
    sendFrame(lane, picture, *cell, sealer, to);
}

void CastRtpSender::continueFlight(CastLane& lane, LanePicture& picture,
                                   const MediaAddress& to) noexcept {
    CastSendState& send = lane.send.get();
    if (!send.pacedFlight) return;
    if (lane.lost.load(std::memory_order_relaxed)) {
        send.pacedFlight.reset();
        send.orderedFrame = 0;
        if (picture.link.ring().next() != nullptr) picture.link.ring().take();
        count(host_.counters.framesSkipped);
        return;
    }
    while (send.pacedFlight && Clock::now() >= send.pacedFlight->nextBurstAt) {
        CastSendState::PacedFlight& pf = *send.pacedFlight;
        const uint32_t burstEnd =
            std::min(pf.nextIdx + SendController::paceBurstDatagrams(pf.paceBps), pf.totalPackets);
        const uint64_t burstNowUs = lane.clockUs(Clock::now());
        for (uint32_t i = pf.nextIdx; i < burstEnd; ++i) {
            const auto seq = static_cast<uint16_t>(pf.firstSeq + i);
            CastSendState::RetransmitSlot& slot =
                send.retransmit[seq % CastSendState::RETRANSMIT_RING];
            if (!slot.valid || slot.rtpSeq != seq || slot.sealedLen == 0) continue;
            slot.sentAtUs = burstNowUs;
            send.feedback.onPacketSent(slot.twccSeq, pf.frame, true, slot.sealedLen, burstNowUs);
            std::span<uint8_t> outBuf = host_.batch.currentBuffer();
            if (slot.sealedLen <= outBuf.size()) {
                std::copy_n(slot.sealed.begin(), slot.sealedLen, outBuf.begin());
                pf.bytesSent += slot.sealedLen;
                host_.batch.commitCurrent(to, slot.sealedLen, &lane);
            }
        }
        pf.nextIdx = burstEnd;
        host_.batch.flush();
        if (pf.nextIdx >= pf.totalPackets) {
            const CastSendState::PacedFlight done = pf;
            send.pacedFlight.reset();
            finishFlight(lane, picture, done.frame, done.refFrame, done.totalPackets,
                         done.totalWireBytes, done.lastTwcc, done.rtpTimestamp, done.startUs,
                         done.captureUs, done.orderedUs, done.changed, done.paceBps);
            return;
        }
        pf.nextBurstAt = pf.startAt + std::chrono::microseconds(
                                          SendController::flightOffsetUs(pf.bytesSent, pf.paceBps));
        if (host_.serveOthers != nullptr) host_.serveOthers(host_.owner, &lane);
    }
}

void CastRtpSender::finishFlight(CastLane& lane, LanePicture& picture, uint32_t frame,
                                 uint32_t refFrame, uint32_t totalPackets, uint32_t totalWireBytes,
                                 uint16_t lastTwcc, uint32_t rtpTimestamp, uint64_t startUs,
                                 uint64_t captureUs, uint64_t orderedUs, bool changed,
                                 uint64_t paceBps) noexcept {
    CastSendState& send = lane.send.get();
    const bool keyframe = refFrame == 0;
    const uint32_t avgWire = totalPackets > 0 ? totalWireBytes / totalPackets : 0U;
    const auto overhead = static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
    SentFlight sent;
    sent.frame = frame;
    sent.refFrame = refFrame;
    sent.plan.frameBytes = totalWireBytes;
    sent.plan.dataShards = totalPackets;
    sent.plan.shardBytes = avgWire > overhead ? avgWire - overhead : avgWire;
    sent.plan.blocks = 1;
    sent.parityShards = 0;
    sent.firstSendUs = startUs;
    sent.lastPacketNumber = lastTwcc;
    sent.paceBps = paceBps;

    send.schedule.onFrameSent(sent, changed, orderedUs, captureUs);
    send.feedback.onFrameFinished(frame, totalPackets, lastTwcc, keyframe, startUs);
    send.lastFrame = frame;
    const uint64_t sentUs = lane.clockUs(Clock::now());
    lane.status.sentFrames.onFrameSent(sentUs, totalWireBytes);

    if (CastFrameMeta* meta = lane.frameMeta.claim()) {
        meta->frame = frame;
        meta->rtpTimestamp = rtpTimestamp;
        meta->drawMs = (lane.ntpEpochAtStartUs + startUs) / 1000ULL;
        lane.frameMeta.publish();
        if (host_.changed.wake != nullptr) host_.changed.wake(host_.changed.target);
    }

    count(host_.counters.framesSent);
    if (keyframe) count(host_.counters.keyframesSent);
    lane.status.framesSent.fetch_add(1, std::memory_order_relaxed);
    if (picture.link.ring().next() != nullptr) picture.link.ring().take();
}

void CastRtpSender::orderPicture(CastLane& lane, LanePicture& picture) noexcept {
    CastSendState& send = lane.send.get();
    const auto none = [&] {
        if (picture.link.withdraw()) send.orderedFrame = 0;
    };
    if (send.schedule.controller().encoderFailed()) return none();
    if (send.pacedFlight) return;
    const uint64_t nowUs = lane.clockUs(Clock::now());
    const FrameSchedule::Due due =
        send.feedback.nextDue(send.schedule, static_cast<uint32_t>(cast::RTP_MAX_DATAGRAM_BYTES),
                              picture.link.blocked(), nowUs);
    send.askAgainUs = send.askAgainUs && due.askAgainUs
                          ? std::min(*send.askAgainUs, *due.askAgainUs)
                          : (due.askAgainUs ? due.askAgainUs : send.askAgainUs);
    const FrameOrder& order = due.order;
    if (order.kind == FrameKind::Skip) return none();
    if (order.frame != send.orderedFrame) {
        send.orderedFrame = order.frame;
        send.orderedUs = nowUs;
    }
    send.flightBytes = order.targetBytes + order.targetBytes / 8;
    picture.link.offer(pictureOrderFrom(order, send.schedule.controller().bitsPerSecond()));
}

void CastRtpSender::refuse(CastLane& lane, LanePicture& picture,
                           SendController::Refused why) noexcept {
    CastSendState& send = lane.send.get();
    SendController& controller = send.schedule.controller();
    controller.onFrameRefused(why, lane.clockUs(Clock::now()));
    send.orderedFrame = 0;
    count(host_.counters.framesSkipped);
    if (controller.encoderFailed()) picture.link.giveUp();
}

void CastRtpSender::leaveOut(CastLane& lane, LanePicture& picture) noexcept {
    CastSendState& send = lane.send.get();
    send.schedule.onFrameLeftOut(lane.clockUs(Clock::now()));
    send.orderedFrame = 0;
    count(host_.counters.framesSkipped);
    if (send.schedule.controller().encoderFailed()) picture.link.giveUp();
}

void CastRtpSender::sendFrame(CastLane& lane, LanePicture& picture, const PictureRing::Cell& cell,
                              net::SrtpSession& sealer, const MediaAddress& to) noexcept {
    CastSendState& send = lane.send.get();
    const auto startAt = Clock::now();
    const uint64_t startUs = lane.clockUs(startAt);
    const uint64_t captureUs = lane.clockUs(cell.capturedAt);
    const uint32_t captureAgeUs = lane.ageUs(cell.capturedAt, startUs);
    const uint64_t measuredStagesUs =
        static_cast<uint64_t>(cell.captureWaitUs) + static_cast<uint64_t>(cell.encodeUs);
    const uint32_t hostQueueUs = captureAgeUs > measuredStagesUs
                                     ? static_cast<uint32_t>(captureAgeUs - measuredStagesUs)
                                     : 0U;
    lane.status.hostQueueUs.store(hostQueueUs, std::memory_order_relaxed);
    const uint32_t rtpTimestamp = send.videoPkt.rtpTimestampFor(captureUs);

    const auto estPackets = static_cast<uint32_t>((cell.size + 1150U) / 1150U);
    uint64_t paceBps = send.schedule.controller().flightPaceBps(estPackets);
    if (paceBps > 0ULL) paceBps = std::min<uint64_t>(paceBps, CastSendState::CAST_PACE_CAP_BPS);
    const bool tryPace = paceBps > 0ULL && estPackets <= CastSendState::RETRANSMIT_RING;

    struct EmitCtx {
        CastRtpSender* self;
        CastLane* lane;
        CastSendState* send;
        net::SrtpSession* sealer;
        MediaAddress to;
        uint32_t frame;
        uint64_t startUs;
        bool deferToRing;
        uint16_t firstSeq = 0;
        uint32_t totalWireBytes = 0;
        uint16_t lastTwcc = 0;
        uint32_t sentCount = 0;
        uint64_t immediateBytesSent = 0;
    };
    EmitCtx ctx{this, &lane, &send, &sealer, to, cell.frame, startUs, tryPace};

    const auto onPacket = [](void* rawCtx, const cast::EmittedRtpPacket& packet) noexcept {
        auto* c = static_cast<EmitCtx*>(rawCtx);
        if (c->deferToRing && c->sentCount >= CastSendState::RETRANSMIT_RING) {
            for (uint32_t i = SendController::FIRST_BURST_DATAGRAMS; i < c->sentCount; ++i) {
                const auto seq = static_cast<uint16_t>(c->firstSeq + i);
                CastSendState::RetransmitSlot& prev =
                    c->send->retransmit[seq % CastSendState::RETRANSMIT_RING];
                if (!prev.valid || prev.rtpSeq != seq) continue;
                c->send->feedback.onPacketSent(prev.twccSeq, c->frame, true, prev.sealedLen,
                                               c->startUs);
                c->self->host_.batch.addRaw(c->to, std::span(prev.sealed).first(prev.sealedLen),
                                            c->lane);
            }
            c->deferToRing = false;
        }

        std::span<uint8_t> outBuf = c->self->host_.batch.currentBuffer();
        if (packet.bytes.size() + net::SrtpSession::MAX_SRTP_OVERHEAD_BYTES > outBuf.size()) {
            count(c->self->host_.counters.datagramsNotSent);
            return;
        }
        std::copy(packet.bytes.begin(), packet.bytes.end(), outBuf.begin());
        const size_t sealedLen = c->sealer->protectRtp(outBuf, packet.bytes.size());
        if (sealedLen == 0) {
            count(c->self->host_.counters.datagramsNotSent);
            return;
        }

        if (c->sentCount == 0) c->firstSeq = packet.rtpSeq;

        CastSendState::RetransmitSlot& slot =
            c->send->retransmit[packet.rtpSeq % CastSendState::RETRANSMIT_RING];
        if (sealedLen <= slot.sealed.size()) {
            std::copy_n(outBuf.begin(), sealedLen, slot.sealed.begin());
            slot.sealedLen = static_cast<uint16_t>(sealedLen);
            slot.rtpSeq = packet.rtpSeq;
            slot.twccSeq = packet.twccSeq;
            slot.sentAtUs = c->startUs;
            slot.valid = true;
            slot.retransmitted = false;
        } else {
            slot.valid = false;
        }

        c->totalWireBytes += static_cast<uint32_t>(sealedLen);
        c->lastTwcc = packet.twccSeq;
        const uint32_t pktIndex = c->sentCount++;

        if (c->deferToRing && pktIndex >= SendController::FIRST_BURST_DATAGRAMS && slot.valid) {
            return;
        }

        c->send->feedback.onPacketSent(packet.twccSeq, c->frame, true,
                                       static_cast<uint32_t>(sealedLen), c->startUs);
        c->immediateBytesSent += sealedLen;
        const bool willFlush = (c->self->host_.batch.size() + 1U) == SenderBatch::BATCH;
        c->self->host_.batch.commitCurrent(c->to, sealedLen, c->lane);
        if (willFlush && !c->deferToRing && c->self->host_.serveOthers != nullptr) {
            c->self->host_.serveOthers(c->self->host_.owner, c->lane);
        }
    };

    const uint32_t emitted = send.videoPkt.packetize(cell.annexB(), captureUs, send.twccSeq,
                                                     send.rtpScratch, onPacket, &ctx);
    host_.batch.flush();
    if (emitted == 0 || ctx.sentCount == 0) {
        refuse(lane, picture, SendController::Refused::Empty);
        picture.link.ring().take();
        return;
    }

    if (ctx.deferToRing && ctx.sentCount > SendController::FIRST_BURST_DATAGRAMS) {
        CastSendState::PacedFlight paced;
        paced.firstSeq = ctx.firstSeq;
        paced.totalPackets = ctx.sentCount;
        paced.nextIdx = SendController::FIRST_BURST_DATAGRAMS;
        paced.totalWireBytes = ctx.totalWireBytes;
        paced.lastTwcc = ctx.lastTwcc;
        paced.frame = cell.frame;
        paced.refFrame = cell.refFrame;
        paced.rtpTimestamp = rtpTimestamp;
        paced.startUs = startUs;
        paced.captureUs = captureUs;
        paced.orderedUs = send.orderedUs;
        paced.changed = cell.changed;
        paced.paceBps = paceBps;
        paced.bytesSent = ctx.immediateBytesSent;
        paced.startAt = startAt;
        paced.nextBurstAt = startAt + std::chrono::microseconds(SendController::flightOffsetUs(
                                          ctx.immediateBytesSent, paceBps));
        send.pacedFlight = paced;
        if (host_.serveOthers != nullptr) host_.serveOthers(host_.owner, &lane);
        continueFlight(lane, picture, to);
        return;
    }

    finishFlight(lane, picture, cell.frame, cell.refFrame, ctx.sentCount, ctx.totalWireBytes,
                 ctx.lastTwcc, rtpTimestamp, startUs, captureUs, send.orderedUs, cell.changed,
                 0ULL);
}

} // namespace satellite::screen
