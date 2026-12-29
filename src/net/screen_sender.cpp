// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_sender.h"

#include "core/bits.h"
#include "core/screen/frame_parity.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

constexpr double MILLION = 1'000'000.0;
constexpr uint32_t SECOND_US = 1'000'000;
constexpr uint32_t CAST_INITIAL_RTT_US = 20'000;

uint32_t lowClock(uint64_t us) noexcept { return static_cast<uint32_t>(us & UINT32_MAX); }

PictureOrder orderFrom(const FrameOrder& order, uint64_t bitsPerSecond) noexcept {
    PictureOrder out;
    switch (order.kind) {
    case FrameKind::Skip:
    case FrameKind::Predicted:
        out.kind = PictureOrderKind::Next;
        break;
    case FrameKind::Repair:
        out.kind = PictureOrderKind::Repair;
        break;
    case FrameKind::Keyframe:
        out.kind = PictureOrderKind::Keyframe;
        break;
    case FrameKind::Again:
        out.kind = PictureOrderKind::Again;
        break;
    }
    out.frame = order.frame;
    out.refFrame = order.refFrame;
    out.targetBytes = order.targetBytes;
    out.maxBytes = order.maxBytes;
    out.bitsPerSecond = bitsPerSecond;
    return out;
}

} // namespace

// ---- the loop -------------------------------------------------------------------

void ScreenSender::run() noexcept {
    while (!shared_.stopping.load(std::memory_order_seq_cst)) {
        shared_.pass.enter();
        const std::optional<Clock::time_point> next = pass();
        shared_.pass.leave();
        shared_.wake.wait(next);
    }
}

std::optional<ScreenSender::Clock::time_point> ScreenSender::pass() noexcept {
    const bool more = takeInbound(INBOUND_IN_A_PASS);
    std::optional<Clock::time_point> next;
    for (size_t offset = 0; offset < MAX_LANES; ++offset) {
        const size_t idx = (rrNative_ + offset) % MAX_LANES;
        ScreenLane* lane = shared_.table[idx].load(std::memory_order_seq_cst);
        if (lane == nullptr) continue;
        turn(*lane);
        Clock::time_point due = Clock::now() + LONGEST_WAIT;
        const LaneSendState& send = lane->send.get();
        for (const std::optional<uint64_t>& dueUs : {send.life.nextDueUs(), send.askAgainUs}) {
            if (dueUs) due = std::min(due, lane->startedAt + std::chrono::microseconds(*dueUs));
        }
        if (send.pacedFlight) due = std::min(due, send.pacedFlight->nextBurstAt);
        next = next ? std::min(*next, due) : due;
    }
    rrNative_ = (rrNative_ + 1U) % MAX_LANES;

    for (size_t offset = 0; offset < MAX_CAST_LANES; ++offset) {
        const size_t idx = (rrCast_ + offset) % MAX_CAST_LANES;
        CastLane* cast = shared_.castTable[idx].load(std::memory_order_seq_cst);
        if (cast == nullptr) continue;
        turnCast(*cast);
        Clock::time_point due = Clock::now() + LONGEST_WAIT;
        const CastSendState& send = cast->send.get();
        if (const std::optional<uint64_t> askUs = send.askAgainUs) {
            due = std::min(due, cast->startedAt + std::chrono::microseconds(*askUs));
        }
        if (send.pacedFlight) due = std::min(due, send.pacedFlight->nextBurstAt);
        next = next ? std::min(*next, due) : due;
    }
    rrCast_ = (rrCast_ + 1U) % MAX_CAST_LANES;

    sizeSendBuffer();
    if (more) return Clock::now();
    return next;
}

ScreenLane* ScreenSender::laneOf(uint32_t streamId) const noexcept {
    for (const auto& slot : shared_.table) {
        ScreenLane* lane = slot.load(std::memory_order_seq_cst);
        if (lane != nullptr && lane->streamId == streamId) return lane;
    }
    return nullptr;
}

CastLane* ScreenSender::castLaneOf(uint64_t castId) const noexcept {
    for (const auto& slot : shared_.castTable) {
        CastLane* lane = slot.load(std::memory_order_seq_cst);
        if (lane != nullptr && lane->id == castId) return lane;
    }
    return nullptr;
}

// ---- what the viewer said ---------------------------------------------------------

bool ScreenSender::hearsNow(const LaneInbound& in) const noexcept {
    if (in.inboundKind == LaneInboundKind::CastRtcp) {
        return flyingCast_ == nullptr || flyingCast_->id != in.castId;
    }
    if (in.inboundKind == LaneInboundKind::CastStunReply) return true;
    if (flying_ == nullptr || in.kind != MediaKind::Report) return true;
    // The controller learns of a flight when the whole of it was sent, so a report
    // that may speak of this one waits; and a repair is a flight of its own.
    ScreenLane* lane = laneOf(in.streamId);
    return lane == nullptr || (lane != flying_ && !lane->send.get().repair);
}

bool ScreenSender::takeInbound(size_t limit) noexcept {
    for (size_t i = 0; i < limit; i++) {
        const LaneInbound* front = shared_.inbound.front();
        if (front == nullptr || !hearsNow(*front)) break;
        // Released before it is heard: a repair it asks for serves the others too.
        const LaneInbound in = *front;
        shared_.inbound.release();
        if (in.inboundKind == LaneInboundKind::CastStunReply) {
            CastLane* cast = castLaneOf(in.castId);
            if (cast != nullptr && in.stunReplyBytes > 0) {
                addRaw(in.from, std::span(in.stunReply).first(in.stunReplyBytes), cast);
            }
        } else if (in.inboundKind == LaneInboundKind::CastRtcp) {
            CastLane* cast = castLaneOf(in.castId);
            if (cast != nullptr) hearCastRtcp(*cast, in);
        } else if (ScreenLane* lane = laneOf(in.streamId)) {
            hear(*lane, in);
        }
    }
    flush();
    return shared_.inbound.front() != nullptr;
}

void ScreenSender::serveOthers(const ScreenLane* flyingNative,
                               const CastLane* flyingCast) noexcept {
    flying_ = flyingNative;
    flyingCast_ = flyingCast;
    takeInbound(INBOUND_IN_A_FLIGHT);
    for (const auto& slot : shared_.table) {
        if (ScreenLane* lane = slot.load(std::memory_order_seq_cst)) sendSound(*lane);
    }
    for (const auto& slot : shared_.castTable) {
        CastLane* cast = slot.load(std::memory_order_seq_cst);
        if (cast == nullptr) continue;
        sendCastDtls(*cast);
        net::SrtpSession* sealer = cast->srtpSealer.load(std::memory_order_seq_cst);
        const MediaAddress to = cast->nominated.load(std::memory_order_acquire);
        if (sealer != nullptr && to.port != 0 && !cast->lost.load(std::memory_order_relaxed)) {
            sendCastSound(*cast, *sealer, to);
        }
    }
    flying_ = nullptr;
    flyingCast_ = nullptr;
}

void ScreenSender::hear(ScreenLane& lane, const LaneInbound& in) noexcept {
    LaneSendState& send = lane.send.get();
    if (!send.life.accepts()) return;
    // The receive thread already refused what is forged or repeated; the packet
    // number settles which of the rest is newest.
    const bool newest = !send.newestHeard || in.packetNumber > *send.newestHeard;
    if (newest) send.newestHeard = in.packetNumber;
    const uint64_t nowUs = lane.clockUs(Clock::now());
    const uint64_t arrivedUs = lane.clockUs(in.arrivedAt);
    if (in.kind == MediaKind::ProbeAck) prove(lane, in, newest);
    // One that can send from elsewhere and never answers there receives nothing, so it
    // must not keep the stream alive.
    const std::optional<MediaAddress>& proven = send.address.proven();
    if (!proven || proven == in.from) { apply(lane, send.life.onDatagram(arrivedUs)); }
    // One the network delayed says nothing about where the viewer is.
    if (newest && send.address.onDatagram(in.from, in.datagramBytes, nowUs)) {
        sendProbe(lane, in.from, send.life.takeProbeId(), UNPADDED_PROBE_BYTES);
    }
    if (in.kind == MediaKind::Ping && send.address.proven() == in.from) {
        if (!send.pongs.allows(nowUs)) return count(shared_.counters.pingsUnanswered);
        PongMessage pong;
        pong.seq = in.ping.seq;
        pong.clientTimeUs = in.ping.clientTimeUs;
        pong.hostReceiveUs = arrivedUs;
        pong.hostSendUs = lane.clockUs(Clock::now());
        add(lane, encodePong(pong, message()));
    } else if (in.kind == MediaKind::Report) {
        if (send.pacedFlight) {
            if (!send.deferredReport || in.packetNumber > send.deferredReport->packetNumber) {
                send.deferredReport = {in.report, in.packetNumber, in.arrivedAt};
            }
            return;
        }
        handleReport(lane, in.report, in.packetNumber, in.arrivedAt);
    }
}

void ScreenSender::handleReport(ScreenLane& lane, const ReportMessage& report,
                                uint64_t packetNumber, Clock::time_point arrivedAt) noexcept {
    LaneSendState& send = lane.send.get();
    count(shared_.counters.reportsReceived);
    lane.status.clientDecodeUs.store(static_cast<uint32_t>(report.decode10us) * 10U,
                                     std::memory_order_relaxed);
    lane.status.clientPipelineUs.store(report.pipelineUs, std::memory_order_relaxed);
    const uint64_t arrivedUs = lane.clockUs(arrivedAt);
    const auto repair = send.schedule.onReport(report, packetNumber, arrivedUs);
    if (send.schedule.controller().largeDatagramsVanish()) {
        send.life.onLargeDatagramsVanish(lane.clockUs(Clock::now()));
    }
    if (!repair) return;
    if (flying_ == nullptr) {
        sendRepair(lane, *repair);
    } else {
        send.repair = repair;
    }
}

void ScreenSender::hearCastRtcp(CastLane& lane, const LaneInbound& in) noexcept {
    CastSendState& send = lane.send.get();
    if (lane.lost.load(std::memory_order_relaxed)) return;
    count(shared_.counters.reportsReceived);
    if (in.rtcp.bye) {
        lane.lost.store(true, std::memory_order_release);
        if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
        return;
    }

    const uint64_t nowUs = lane.clockUs(in.arrivedAt);
    const uint64_t nowNtp = cast::unixUsToNtp(lane.ntpEpochAtStartUs + nowUs);

    // Answer NACKs from the recent-packet ring: at most once per packet and only while
    // the retransmit can still arrive in time. Resend the already-protected SRTP bytes
    // verbatim (RFC 7714 §9.1) so AES-GCM never reuses a (SSRC, ROC, seq) nonce with
    // modified AAD.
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

            std::span<uint8_t> outBuf(buffers_[batched_]);
            if (slot.sealedLen == 0 || slot.sealedLen > outBuf.size()) continue;
            std::copy_n(slot.sealed.begin(), slot.sealedLen, outBuf.begin());
            batch_[batched_] = {to, outBuf.first(slot.sealedLen)};
            batched_++;
            lane.status.bytesSent.fetch_add(slot.sealedLen, std::memory_order_relaxed);
            count(shared_.counters.bytesSent, slot.sealedLen);
            count(shared_.counters.repairShardsSent);
            if (batched_ == BATCH) flush();
        }
    }

    send.feedback.onRtcp(in.rtcp, nowUs, nowNtp, send.schedule);
}

void ScreenSender::prove(ScreenLane& lane, const LaneInbound& in, bool newest) noexcept {
    LaneSendState& send = lane.send.get();
    // A delayed answer from the address before must not pull the stream back.
    if (!newest && send.address.proven() && send.address.proven() != in.from) return;
    const uint64_t arrivedUs = lane.clockUs(in.arrivedAt);
    const bool first = !send.address.proven();
    const auto proof = send.address.onProbeAck(in.from, in.probeAck, arrivedUs);
    if (!proof) return;
    if (first) send.schedule.start(arrivedUs, proof->tookUs);
    if (proof->moved) {
        if (!first) send.schedule.onAddressMoved();
        apply(lane, send.life.onProven(lane.clockUs(Clock::now())));
        lane.status.sendsTo.store(in.from, std::memory_order_release);
        if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
    }
    if (proof->datagramBytes > UNPADDED_PROBE_BYTES) {
        send.life.onProbeAck(proof->probeId, proof->datagramBytes);
    }
    lane.status.opened.store(true, std::memory_order_relaxed);
}

void ScreenSender::sendProbe(ScreenLane& lane, const MediaAddress& to, uint16_t probeId,
                             size_t datagramBytes) noexcept {
    LaneSendState& send = lane.send.get();
    const ProbeMessage probe{probeId, send.tokens.next()};
    addTo(lane, to, encodeProbe(probe, datagramBytes - MEDIA_OVERHEAD_BYTES, message()));
    send.address.onProbeSent(to, probe, datagramBytes, lane.clockUs(Clock::now()));
}

// ---- one stream's turn --------------------------------------------------------------

void ScreenSender::turn(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    obey(lane);
    apply(lane, send.life.tick(lane.clockUs(Clock::now())));
    // Sound and hardware cursor first: small packets that must not wait for a whole flight.
    sendSound(lane);
    sendCursor(lane);
    if (const std::optional<RepairOrder> repair = std::exchange(send.repair, std::nullopt)) {
        sendRepair(lane, *repair);
    }
    send.askAgainUs.reset();
    if (LanePicture* picture = lane.picture.load(std::memory_order_seq_cst)) {
        // obey() ran before this load, so a picture that came in between is taken up
        // at the next turn, which its notify already asked for.
        if (picture->serial == send.pictureSerial) {
            continueFlight(lane, *picture);
            answerPicture(lane, *picture);
            orderPicture(lane, *picture);
        }
    }
    flush();
    publishStatus(lane);
}

void ScreenSender::turnCast(CastLane& lane) noexcept {
    CastSendState& send = lane.send.get();
    sendCastDtls(lane);

    const uint64_t nowUs = lane.clockUs(Clock::now());
    // RFC 7675 consent freshness: drop the stream if valid STUN checks stop for 30 s.
    const uint64_t lastStun = lane.lastStunUs.load(std::memory_order_acquire);
    if (lastStun != 0 && nowUs > lastStun &&
        nowUs - lastStun >= cast::IceLite::CONSENT_TIMEOUT_US) {
        if (!lane.lost.exchange(true, std::memory_order_release)) {
            if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
        }
    }

    net::SrtpSession* sealer = lane.srtpSealer.load(std::memory_order_seq_cst);
    const MediaAddress to = lane.nominated.load(std::memory_order_acquire);
    send.askAgainUs.reset();
    if (sealer != nullptr && to.port != 0 && !lane.lost.load(std::memory_order_relaxed)) {
        obeyCast(lane, nowUs);
        sendCastSr(lane, *sealer, to, nowUs);
        sendCastSound(lane, *sealer, to);
        if (LanePicture* picture = lane.picture.load(std::memory_order_seq_cst)) {
            if (picture->serial == send.pictureSerial) {
                continueCastFlight(lane, *picture, to);
                answerCastPicture(lane, *picture, *sealer, to);
                orderCastPicture(lane, *picture);
            }
        }
    }
    flush();
    publishCastStatus(lane);
}

void ScreenSender::obey(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    const uint64_t nowUs = lane.clockUs(Clock::now());
    LanePicture* picture = lane.picture.load(std::memory_order_seq_cst);
    const uint32_t serial = picture != nullptr ? picture->serial : 0;
    if (serial != send.pictureSerial) {
        send.pictureSerial = serial;
        send.tuningGen = 0;
        send.pacedFlight.reset();
        send.deferredReport.reset();
        send.repair.reset();
        send.orderedFrame = 0;
        send.flightBytes = 0;
        if (picture != nullptr) {
            send.schedule = FrameSchedule(picture->limits, send.lastFrame, send.schedule.watch());
            send.life.setPicture(true, picture->limits.bitrate.frameIntervalUs, nowUs);
        } else {
            send.life.setPicture(false, 0, nowUs);
        }
    }
    if (picture != nullptr) {
        const uint32_t gen = picture->tuningGen.load(std::memory_order_acquire);
        if (gen != send.tuningGen) {
            send.tuningGen = gen;
            const uint64_t packed = picture->rateTuningPacked.load(std::memory_order_acquire);
            send.schedule.setRateTuning(LanePicture::unpackUserCapBps(packed),
                                        LanePicture::unpackPacingMode(packed));
        }
        send.life.setPictureBlocked(picture->link.blocked());
    }
    const uint8_t reason = lane.endReason.load(std::memory_order_seq_cst);
    if (reason != 0) apply(lane, send.life.end(static_cast<EndReason>(reason), nowUs));
}

void ScreenSender::obeyCast(CastLane& lane, uint64_t nowUs) noexcept {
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
                // WEB-CAST-02: preserve smoothed bandwidth & TWCC clock domain across
                // pictureSerial reconfigures instead of dropping back to cold 8 Mbps!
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

void ScreenSender::apply(ScreenLane& lane, const LifeEffects& effects) noexcept {
    LaneSendState& send = lane.send.get();
    for (const LifeEffect& effect : effects) {
        switch (effect.kind) {
        case LifeEffectKind::SendProbe:
            sendProbe(lane, send.address.proven().value_or(send.address.offered()), effect.probeId,
                      effect.datagramBytes);
            break;
        case LifeEffectKind::StartMedia:
            send.schedule.controller().restart();
            break;
        case LifeEffectKind::PauseMedia:
            break; // orderPicture withdraws the order
        case LifeEffectKind::SendIdle: {
            IdleMessage idle;
            idle.state = effect.idleState;
            idle.newestFrame = send.pictureSerial != 0 ? send.lastFrame : 0;
            idle.sendTimeUs = lowClock(lane.clockUs(Clock::now()));
            add(lane, encodeIdle(idle, message()));
            break;
        }
        case LifeEffectKind::SendEnd:
            add(lane, encodeEnd({static_cast<uint8_t>(effect.reason)}, message()));
            break;
        case LifeEffectKind::Closed:
            flush();
            lane.status.closed.store(static_cast<uint8_t>(effect.reason),
                                     std::memory_order_release);
            if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
            break;
        }
    }
}

void ScreenSender::publishStatus(ScreenLane& lane) noexcept {
    const LaneSendState& send = lane.send.get();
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

void ScreenSender::publishCastStatus(CastLane& lane) noexcept {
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

// ---- Cast DTLS & RTCP SR -----------------------------------------------------------

void ScreenSender::sendCastDtls(CastLane& lane) noexcept {
    const MediaAddress to = lane.nominated.load(std::memory_order_acquire);
    while (const DtlsDatagram* pkt = lane.dtlsOutbound.front()) {
        if (to.port != 0 && pkt->size > 0 && pkt->size <= MEDIA_DATAGRAM_MAX_BYTES) {
            addRaw(to, pkt->span(), &lane);
        }
        lane.dtlsOutbound.release();
    }
    flush();
}

void ScreenSender::sendCastSr(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to,
                              uint64_t nowUs) noexcept {
    CastSendState& send = lane.send.get();
    if (send.lastSrUs != 0 && nowUs < send.lastSrUs + CAST_SR_INTERVAL_US) return;
    send.lastSrUs = nowUs;

    const auto emitSr = [&](uint32_t ssrc, uint32_t rtpTs, uint32_t pkts, uint32_t octets,
                            std::string_view trackCname) {
        std::span<uint8_t> outBuf(buffers_[batched_]);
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
        batch_[batched_] = {to, outBuf.first(sealedLen)};
        batched_++;
        lane.status.bytesSent.fetch_add(sealedLen, std::memory_order_relaxed);
        count(shared_.counters.bytesSent, sealedLen);
        if (batched_ == BATCH) flush();
    };

    emitSr(lane.videoSsrc, send.videoPkt.rtpTimestampFor(nowUs), send.videoPkt.packetsSent(),
           send.videoPkt.octetsSent(), lane.videoCname);
    if (lane.hasAudio && send.hasAudioSent) {
        emitSr(lane.audioSsrc, send.audioPkt.rtpTimestampFor(nowUs), send.audioPkt.packetsSent(),
               send.audioPkt.octetsSent(), lane.audioCname);
    }
}

// ---- sound -------------------------------------------------------------------------

void ScreenSender::sendSound(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    const bool wanted =
        lane.soundOn.load(std::memory_order_seq_cst) && send.life.state() == LifeState::Live;
    while (const SoundPacket* packet = lane.sound.front()) {
        if (wanted) {
            const auto now = Clock::now();
            const uint64_t nowUs = lane.clockUs(now);
            AudioHeader header;
            header.seq = send.soundSeq + 1;
            header.flags = encodeAudioChannelFlags(packet->channels);
            header.sendTimeUs = lowClock(nowUs);
            header.captureAgeUs = lane.ageUs(packet->capturedAt, nowUs);
            // Suppress AUDIO_FLAG_REDUNDANT across live channel-count switches so a client
            // never feeds a stale previous-layout Opus packet into a newly rebuilt decoder.
            const bool channelChanged =
                send.previousSoundChannels != 0U && packet->channels != send.previousSoundChannels;
            const bool redundant =
                !channelChanged && send.schedule.controller().redundantSound(nowUs);
            const auto previous =
                redundant ? send.previousSound.packet() : std::span<const uint8_t>{};
            const size_t bytes = encodeAudio(header, packet->packet(), previous, message());
            if (bytes != 0) {
                add(lane, bytes);
                send.soundSeq++;
                send.previousSound = *packet;
                send.previousSoundChannels = packet->channels;
                count(shared_.counters.soundPacketsSent);
            }
        }
        lane.sound.release();
    }
    flush();
}

void ScreenSender::sendCursor(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    const bool live = send.life.state() == LifeState::Live && send.address.proven();
    while (const CursorPacket* pkt = lane.cursor.front()) {
        if (live) {
            const size_t bytes = encodeCursor(pkt->header, pkt->shapeChunk(), message());
            if (bytes != 0) add(lane, bytes);
        }
        lane.cursor.release();
    }
    flush();
}

void ScreenSender::sendCastSound(CastLane& lane, net::SrtpSession& sealer,
                                 const MediaAddress& to) noexcept {
    const auto silenceFrame = cast::OpusRtpPacketizer::silenceFrameForPtime(lane.audioPtimeMs);
    CastSendState& send = lane.send.get();
    const bool wanted = lane.hasAudio && lane.soundOn.load(std::memory_order_seq_cst);
    const auto emitAudioPacket = [&](std::span<const uint8_t> payload, uint64_t captureUs,
                                     uint64_t nowUs, bool talkspurt) noexcept {
        std::span<uint8_t> outBuf(buffers_[batched_]);
        const uint16_t twccBefore = send.twccSeq;
        const size_t plainLen = send.audioPkt.packetize(
            payload, captureUs, talkspurt, send.twccSeq,
            outBuf.first(outBuf.size() - net::SrtpSession::MAX_SRTP_OVERHEAD_BYTES));
        if (plainLen == 0) return;
        const size_t sealedLen = sealer.protectRtp(outBuf, plainLen);
        if (sealedLen == 0) {
            count(shared_.counters.datagramsNotSent);
            return;
        }
        send.feedback.onPacketSent(twccBefore, 0, false, static_cast<uint32_t>(sealedLen), nowUs);
        send.hasAudioSent = true;
        send.lastAudioSendUs = nowUs;
        batch_[batched_] = {to, outBuf.first(sealedLen)};
        batched_++;
        lane.status.bytesSent.fetch_add(sealedLen, std::memory_order_relaxed);
        count(shared_.counters.bytesSent, sealedLen);
        count(shared_.counters.soundPacketsSent);
        if (batched_ == BATCH) flush();
    };

    if (wanted) {
        send.prevSoundOn = true;
        send.silenceTailRemaining = 0;
    } else if (send.prevSoundOn) {
        // On live mute transition (true -> false), emit a 60 ms ptime-matched RFC 6716
        // stereo CELT silence tail so the receiver fades cleanly without WebRTC restart.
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

    // Drain any pending mute silence tail even if host sound capture was stopped.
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
    flush();
}

// ---- the picture ---------------------------------------------------------------------

void ScreenSender::answerPicture(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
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
    // If a speculative pipelined P-frame was encoded during the previous paced flight,
    // verify the controller did not subsequently demand a keyframe (e.g. from a deferred report).
    if (cell->refFrame != 0 && send.schedule.controller().keyframeAsked()) {
        send.orderedFrame = 0;
        count(shared_.counters.framesSkipped);
        picture.link.ring().take();
        return;
    }
    // One that arrives while nothing may be sent is dropped; its number is used
    // again, by the keyframe the viewer comes back to.
    if (send.life.state() == LifeState::Live && send.address.proven()) {
        lane.status.captureUs.store(cell->captureWaitUs, std::memory_order_relaxed);
        lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
        lane.status.hdr10.store(cell->hdr10, std::memory_order_relaxed);
        sendFrame(lane, picture, *cell);
        return;
    }
    send.orderedFrame = 0;
    count(shared_.counters.framesSkipped);
    lane.status.captureUs.store(cell->captureWaitUs, std::memory_order_relaxed);
    lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
    lane.status.hdr10.store(cell->hdr10, std::memory_order_relaxed);
    picture.link.ring().take();
}

void ScreenSender::continueFlight(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    if (!send.pacedFlight) return;
    const PictureRing::Cell* cell = picture.link.ring().next();
    if (cell == nullptr || send.life.state() != LifeState::Live || !send.address.proven()) {
        send.pacedFlight.reset();
        send.deferredReport.reset();
        send.orderedFrame = 0;
        if (cell != nullptr) picture.link.ring().take();
        count(shared_.counters.framesSkipped);
        return;
    }
    while (send.pacedFlight && Clock::now() >= send.pacedFlight->nextBurstAt) {
        LaneSendState::PacedFlight& pf = *send.pacedFlight;
        const Flight flight{*cell, pf.plan, pf.parityShards, pf.flags};
        const uint32_t totalShards = pf.plan.dataShards + pf.parityShards;
        const uint32_t burstEnd =
            std::min(pf.nextShard + SendController::paceBurstDatagrams(pf.paceBps), totalShards);
        sendShardRange(lane, flight, pf.nextShard, burstEnd, pf.lastPacketNumber, &pf.bytesSent,
                       /*serveBetweenBatches=*/false);
        pf.nextShard = burstEnd;
        flush();
        if (pf.nextShard >= totalShards) {
            const LaneSendState::PacedFlight done = pf;
            send.pacedFlight.reset();
            finishFlight(lane, picture, *cell, done.plan, done.parityShards, done.startUs,
                         done.orderedUs, done.lastPacketNumber, done.paceBps);
            return;
        }
        pf.nextBurstAt = pf.startAt + std::chrono::microseconds(
                                          SendController::flightOffsetUs(pf.bytesSent, pf.paceBps));
        serveOthers(&lane, nullptr);
    }
}

void ScreenSender::answerCastPicture(CastLane& lane, LanePicture& picture, net::SrtpSession& sealer,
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
        refuseCast(lane, picture, SendController::Refused::TooLarge);
        return;
    case PictureLink::Answer::Empty:
        refuseCast(lane, picture, SendController::Refused::Empty);
        return;
    case PictureLink::Answer::LeftOut:
        leaveOutCast(lane, picture);
        return;
    case PictureLink::Answer::Picture:
        break;
    }
    const PictureRing::Cell* cell = picture.link.ring().next();
    if (cell == nullptr) return;
    lane.status.captureUs.store(cell->captureWaitUs, std::memory_order_relaxed);
    lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
    lane.status.hdr10.store(cell->hdr10, std::memory_order_relaxed);
    sendCastFrame(lane, picture, *cell, sealer, to);
}

void ScreenSender::continueCastFlight(CastLane& lane, LanePicture& picture,
                                      const MediaAddress& to) noexcept {
    CastSendState& send = lane.send.get();
    if (!send.pacedFlight) return;
    if (lane.lost.load(std::memory_order_relaxed)) {
        send.pacedFlight.reset();
        send.orderedFrame = 0;
        if (picture.link.ring().next() != nullptr) picture.link.ring().take();
        count(shared_.counters.framesSkipped);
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
            std::span<uint8_t> outBuf(buffers_[batched_]);
            if (slot.sealedLen <= outBuf.size()) {
                std::copy_n(slot.sealed.begin(), slot.sealedLen, outBuf.begin());
                batch_[batched_] = {to, outBuf.first(slot.sealedLen)};
                batched_++;
                lane.status.bytesSent.fetch_add(slot.sealedLen, std::memory_order_relaxed);
                count(shared_.counters.bytesSent, slot.sealedLen);
                pf.bytesSent += slot.sealedLen;
                if (batched_ == BATCH) flush();
            }
        }
        pf.nextIdx = burstEnd;
        flush();
        if (pf.nextIdx >= pf.totalPackets) {
            const CastSendState::PacedFlight done = pf;
            send.pacedFlight.reset();
            finishCastFlight(lane, picture, done.frame, done.refFrame, done.totalPackets,
                             done.totalWireBytes, done.lastTwcc, done.rtpTimestamp, done.startUs,
                             done.captureUs, done.orderedUs, done.changed, done.paceBps);
            return;
        }
        pf.nextBurstAt = pf.startAt + std::chrono::microseconds(
                                          SendController::flightOffsetUs(pf.bytesSent, pf.paceBps));
        serveOthers(nullptr, &lane);
    }
}

void ScreenSender::finishCastFlight(CastLane& lane, LanePicture& picture, uint32_t frame,
                                    uint32_t refFrame, uint32_t totalPackets,
                                    uint32_t totalWireBytes, uint16_t lastTwcc,
                                    uint32_t rtpTimestamp, uint64_t startUs, uint64_t captureUs,
                                    uint64_t orderedUs, bool changed, uint64_t paceBps) noexcept {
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
        if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
    }

    count(shared_.counters.framesSent);
    if (keyframe) count(shared_.counters.keyframesSent);
    lane.status.framesSent.fetch_add(1, std::memory_order_relaxed);
    if (picture.link.ring().next() != nullptr) picture.link.ring().take();
}

void ScreenSender::orderPicture(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    const auto none = [&] {
        if (picture.link.withdraw()) send.orderedFrame = 0;
    };
    if (send.life.state() != LifeState::Live || send.schedule.controller().encoderFailed()) {
        return none();
    }
    const uint64_t nowUs = lane.clockUs(Clock::now());
    if (send.pacedFlight) {
        // Overlap next-frame capture/encode with wire pacing while the ring still has
        // free cells and the path/decoder are not backed up, eliminating 5-12 ms stalls.
        const PictureRing::Cell* curCell = picture.link.ring().next();
        if (curCell == nullptr || picture.link.answered() || picture.link.blocked() ||
            !picture.link.ring().hasFreeSlot() || send.schedule.pathWait().full() ||
            send.schedule.pace().behind()) {
            return;
        }
        const uint32_t nextFrame = curCell->frame + 1U;
        if (send.orderedFrame == nextFrame) return;
        const FrameSchedule::Due due =
            send.schedule.due(send.life.datagramLimit(), /*blocked=*/false, nowUs);
        if (due.order.kind != FrameKind::Predicted && due.order.kind != FrameKind::Keyframe) {
            return;
        }
        PictureOrder pipelined = orderFrom(due.order, send.schedule.controller().bitsPerSecond());
        pipelined.kind = PictureOrderKind::Next;
        pipelined.frame = nextFrame;
        pipelined.refFrame = curCell->frame;
        send.orderedFrame = nextFrame;
        send.orderedUs = nowUs;
        picture.link.offer(pipelined);
        return;
    }
    const FrameSchedule::Due due =
        send.schedule.due(send.life.datagramLimit(), picture.link.blocked(), nowUs);
    send.askAgainUs = due.askAgainUs;
    const FrameOrder& order = due.order;
    if (order.kind == FrameKind::Skip) return none();
    if (order.frame != send.orderedFrame) {
        send.orderedFrame = order.frame;
        send.orderedUs = nowUs;
    }
    // The headers and the parity that go with it, near enough to size a buffer.
    send.flightBytes = order.targetBytes + order.targetBytes / 4;
    picture.link.offer(orderFrom(order, send.schedule.controller().bitsPerSecond()));
}

void ScreenSender::orderCastPicture(CastLane& lane, LanePicture& picture) noexcept {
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
    picture.link.offer(orderFrom(order, send.schedule.controller().bitsPerSecond()));
}

void ScreenSender::refuse(ScreenLane& lane, LanePicture& picture,
                          SendController::Refused why) noexcept {
    LaneSendState& send = lane.send.get();
    SendController& controller = send.schedule.controller();
    controller.onFrameRefused(why, lane.clockUs(Clock::now()));
    send.orderedFrame = 0;
    count(shared_.counters.framesSkipped);
    if (controller.encoderFailed()) picture.link.giveUp();
}

void ScreenSender::refuseCast(CastLane& lane, LanePicture& picture,
                              SendController::Refused why) noexcept {
    CastSendState& send = lane.send.get();
    SendController& controller = send.schedule.controller();
    controller.onFrameRefused(why, lane.clockUs(Clock::now()));
    send.orderedFrame = 0;
    count(shared_.counters.framesSkipped);
    if (controller.encoderFailed()) picture.link.giveUp();
}

void ScreenSender::leaveOut(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    send.schedule.onFrameLeftOut(lane.clockUs(Clock::now()));
    send.orderedFrame = 0; // the same number again, and a new order
    count(shared_.counters.framesSkipped);
    if (send.schedule.controller().encoderFailed()) picture.link.giveUp();
}

void ScreenSender::leaveOutCast(CastLane& lane, LanePicture& picture) noexcept {
    CastSendState& send = lane.send.get();
    send.schedule.onFrameLeftOut(lane.clockUs(Clock::now()));
    send.orderedFrame = 0;
    count(shared_.counters.framesSkipped);
    if (send.schedule.controller().encoderFailed()) picture.link.giveUp();
}
void ScreenSender::sizeSendBuffer() noexcept {
    size_t wanted = 0;
    for (const auto& slot : shared_.table) {
        ScreenLane* lane = slot.load(std::memory_order_seq_cst);
        if (lane != nullptr) wanted += 2 * lane->send.get().flightBytes;
    }
    for (const auto& slot : shared_.castTable) {
        CastLane* cast = slot.load(std::memory_order_seq_cst);
        if (cast != nullptr) wanted += 2 * cast->send.get().flightBytes;
    }
    wanted = std::max(wanted, SEND_BUFFER_MIN);
    // Rates move all the time; the system is asked when it matters.
    if (wanted <= sendBufferAsked_ && wanted >= sendBufferAsked_ / 4) return;
    sendBufferAsked_ = wanted + wanted / 4;
    shared_.socket.setSendBuffer(sendBufferAsked_);
}

void ScreenSender::sendShard(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept {
    if (shard < flight.plan.dataShards) {
        addData(lane, flight, shard);
    } else {
        addParity(lane, flight, flight.plan.blockOf(shard), flight.plan.rowOf(shard));
    }
}

void ScreenSender::sendShardRange(ScreenLane& lane, const Flight& flight, uint32_t firstShard,
                                  uint32_t endShard, uint64_t& lastPacketNumber,
                                  uint64_t* bytesSent, bool serveBetweenBatches) noexcept {
    LaneSendState& send = lane.send.get();
    uint32_t shard = firstShard;
    // Emit data shards in [firstShard, min(endShard, dataShards)).
    const uint32_t dataEnd = std::min(endShard, flight.plan.dataShards);
    for (; shard < dataEnd; shard++) {
        addData(lane, flight, shard);
        lastPacketNumber = send.lastPacketNumber;
        if (bytesSent != nullptr) {
            *bytesSent += flight.plan.bytesOf(shard) + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
        }
        if (serveBetweenBatches && batched_ == 0) serveOthers(&lane, nullptr);
    }
    // Emit parity shards grouped by contiguous (block, row) runs so writeParityRows()
    // reads each source block ONCE across all rows in the batch instead of p times.
    while (shard < endShard) {
        const uint32_t block = flight.plan.blockOf(shard);
        const uint32_t firstRow = flight.plan.rowOf(shard);
        uint32_t runEnd = shard + 1U;
        while (runEnd < endShard && flight.plan.blockOf(runEnd) == block &&
               flight.plan.rowOf(runEnd) == firstRow + (runEnd - shard)) {
            runEnd++;
        }
        addParityRun(lane, flight, block, firstRow, runEnd - shard, &lastPacketNumber, bytesSent,
                     nullptr, serveBetweenBatches);
        shard = runEnd;
    }
}

void ScreenSender::finishFlight(ScreenLane& lane, LanePicture& picture,
                                const PictureRing::Cell& cell, const ShardPlan& plan,
                                uint32_t parityShards, uint64_t startUs, uint64_t orderedUs,
                                uint64_t lastPacketNumber, uint64_t paceBps) noexcept {
    LaneSendState& send = lane.send.get();
    SentFlight sent;
    sent.frame = cell.frame;
    sent.refFrame = cell.refFrame;
    sent.plan = plan;
    sent.parityShards = parityShards;
    sent.firstSendUs = startUs;
    sent.lastPacketNumber = lastPacketNumber;
    sent.paceBps = paceBps;
    send.schedule.onFrameSent(sent, cell.changed, orderedUs, lane.clockUs(cell.capturedAt));
    send.lastFrame = cell.frame;
    const uint64_t sentUs = lane.clockUs(Clock::now());
    send.life.onFrameSent(sentUs);
    const uint32_t datagrams = plan.dataShards + parityShards;
    lane.status.sentFrames.onFrameSent(
        sentUs, plan.frameBytes + parityShards * plan.shardBytes +
                    datagrams * static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES));

    count(shared_.counters.framesSent);
    count(shared_.counters.parityShardsSent, parityShards);
    if (cell.refFrame == 0) count(shared_.counters.keyframesSent);
    lane.status.framesSent.fetch_add(1, std::memory_order_relaxed);
    picture.link.ring().take();

    if (const auto deferred = std::exchange(send.deferredReport, std::nullopt)) {
        handleReport(lane, deferred->report, deferred->packetNumber, deferred->arrivedAt);
    }
}

void ScreenSender::sendFrame(ScreenLane& lane, LanePicture& picture,
                             const PictureRing::Cell& cell) noexcept {
    LaneSendState& send = lane.send.get();
    const auto shardLimit = static_cast<uint32_t>(send.life.datagramLimit() - MEDIA_OVERHEAD_BYTES -
                                                  VIDEO_HEADER_BYTES);
    const auto startAt = Clock::now();
    const uint64_t startUs = lane.clockUs(startAt);
    const uint32_t captureAgeUs = lane.ageUs(cell.capturedAt, startUs);
    const uint64_t measuredStagesUs =
        static_cast<uint64_t>(cell.captureWaitUs) + static_cast<uint64_t>(cell.encodeUs);
    const uint32_t hostQueueUs = captureAgeUs > measuredStagesUs
                                     ? static_cast<uint32_t>(captureAgeUs - measuredStagesUs)
                                     : 0U;
    lane.status.hostQueueUs.store(hostQueueUs, std::memory_order_relaxed);
    const bool keyframe = cell.refFrame == 0;
    const uint32_t flagBits = (keyframe ? bits::u32(VIDEO_FLAG_KEYFRAME) : 0U) |
                              (cell.hdr10 ? bits::u32(VIDEO_FLAG_HDR10) : 0U) |
                              (cell.chroma444 ? bits::u32(VIDEO_FLAG_CHROMA_444) : 0U);
    Flight flight{cell, planFrame(cell.size, shardLimit), 0, bits::lowByte(flagBits)};
    if (!flight.plan.valid()) {
        refuse(lane, picture, SendController::Refused::TooLarge);
        picture.link.ring().take();
        return;
    }
    flight.parityShards = send.schedule.controller().parityShards(flight.plan, startUs);
    const uint32_t totalShards = flight.plan.dataShards + flight.parityShards;
    const uint64_t paceBps = send.schedule.controller().flightPaceBps(totalShards);
    if (paceBps == 0) {
        uint64_t lastOfFlight = 0;
        sendShardRange(lane, flight, 0, totalShards, lastOfFlight, nullptr,
                       /*serveBetweenBatches=*/true);
        flush();
        finishFlight(lane, picture, cell, flight.plan, flight.parityShards, startUs, send.orderedUs,
                     lastOfFlight, 0);
        return;
    }
    uint64_t bytesSent = 0;
    uint64_t lastOfFlight = 0;
    const uint32_t firstBurst = std::min(SendController::FIRST_BURST_DATAGRAMS, totalShards);
    sendShardRange(lane, flight, 0, firstBurst, lastOfFlight, &bytesSent,
                   /*serveBetweenBatches=*/false);
    flush();
    LaneSendState::PacedFlight paced;
    paced.plan = flight.plan;
    paced.parityShards = flight.parityShards;
    paced.flags = flight.flags;
    paced.nextShard = firstBurst;
    paced.bytesSent = bytesSent;
    paced.paceBps = paceBps;
    paced.startUs = startUs;
    paced.orderedUs = send.orderedUs;
    paced.startAt = startAt;
    paced.nextBurstAt =
        startAt + std::chrono::microseconds(SendController::flightOffsetUs(bytesSent, paceBps));
    paced.lastPacketNumber = lastOfFlight;
    send.pacedFlight = paced;
    serveOthers(&lane, nullptr);
    continueFlight(lane, picture);
}

void ScreenSender::sendCastFrame(CastLane& lane, LanePicture& picture,
                                 const PictureRing::Cell& cell, net::SrtpSession& sealer,
                                 const MediaAddress& to) noexcept {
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

    // Estimate RTP packet count to decide whether to pace out of retransmit[].
    const auto estPackets = static_cast<uint32_t>((cell.size + 1150U) / 1150U);
    uint64_t paceBps = send.schedule.controller().flightPaceBps(estPackets);
    if (paceBps > 0ULL) paceBps = std::min<uint64_t>(paceBps, CastSendState::CAST_PACE_CAP_BPS);
    const bool tryPace = paceBps > 0ULL && estPackets <= CastSendState::RETRANSMIT_RING;

    struct EmitCtx {
        ScreenSender* self;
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
        // If an unexpectedly fragmented frame exceeds RETRANSMIT_RING, flush already-deferred
        // packets BEFORE taking outBuf = buffers_[batched_] and sealing the new packet, because
        // addRaw() writes into buffers_[0..BATCH-1] and would otherwise overwrite outBuf!
        if (c->deferToRing && c->sentCount >= CastSendState::RETRANSMIT_RING) {
            for (uint32_t i = SendController::FIRST_BURST_DATAGRAMS; i < c->sentCount; ++i) {
                const auto seq = static_cast<uint16_t>(c->firstSeq + i);
                CastSendState::RetransmitSlot& prev =
                    c->send->retransmit[seq % CastSendState::RETRANSMIT_RING];
                if (!prev.valid || prev.rtpSeq != seq) continue;
                c->send->feedback.onPacketSent(prev.twccSeq, c->frame, true, prev.sealedLen,
                                               c->startUs);
                c->self->addRaw(c->to, std::span(prev.sealed).first(prev.sealedLen), c->lane);
            }
            c->deferToRing = false;
        }

        std::span<uint8_t> outBuf(c->self->buffers_[c->self->batched_]);
        if (packet.bytes.size() + net::SrtpSession::MAX_SRTP_OVERHEAD_BYTES > outBuf.size()) {
            count(c->self->shared_.counters.datagramsNotSent);
            return;
        }
        std::copy(packet.bytes.begin(), packet.bytes.end(), outBuf.begin());
        const size_t sealedLen = c->sealer->protectRtp(outBuf, packet.bytes.size());
        if (sealedLen == 0) {
            count(c->self->shared_.counters.datagramsNotSent);
            return;
        }

        if (c->sentCount == 0) c->firstSeq = packet.rtpSeq;

        // Save already-protected SRTP packet for RFC 7714 §9.1-safe at-most-once NACK
        // retransmission (and zero-copy paced burst transmission).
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
        c->self->batch_[c->self->batched_] = {c->to, outBuf.first(sealedLen)};
        c->self->batched_++;
        c->lane->status.bytesSent.fetch_add(sealedLen, std::memory_order_relaxed);
        count(c->self->shared_.counters.bytesSent, sealedLen);
        if (c->self->batched_ == BATCH) {
            c->self->flush();
            if (!c->deferToRing) c->self->serveOthers(nullptr, c->lane);
        }
    };

    const uint32_t emitted = send.videoPkt.packetize(cell.annexB(), captureUs, send.twccSeq,
                                                     send.rtpScratch, onPacket, &ctx);
    flush();
    if (emitted == 0 || ctx.sentCount == 0) {
        refuseCast(lane, picture, SendController::Refused::Empty);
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
        serveOthers(nullptr, &lane);
        continueCastFlight(lane, picture, to);
        return;
    }

    finishCastFlight(lane, picture, cell.frame, cell.refFrame, ctx.sentCount, ctx.totalWireBytes,
                     ctx.lastTwcc, rtpTimestamp, startUs, captureUs, send.orderedUs, cell.changed,
                     0ULL);
}

void ScreenSender::sendRepair(ScreenLane& lane, const RepairOrder& order) noexcept {
    LaneSendState& send = lane.send.get();
    LanePicture* picture = lane.picture.load(std::memory_order_seq_cst);
    const PictureRing::Cell* cell = picture != nullptr && picture->serial == send.pictureSerial
                                        ? picture->link.ring().kept(order.flight.frame)
                                        : nullptr;
    if (cell == nullptr || cell->size != order.flight.plan.frameBytes) {
        send.schedule.controller().restart();
        return;
    }
    uint32_t flagBits = bits::u32(VIDEO_FLAG_REPAIR);
    if (cell->refFrame == 0) flagBits |= bits::u32(VIDEO_FLAG_KEYFRAME);
    if (cell->hdr10) flagBits |= bits::u32(VIDEO_FLAG_HDR10);
    if (cell->chroma444) flagBits |= bits::u32(VIDEO_FLAG_CHROMA_444);
    const uint8_t flags = bits::lowByte(flagBits);
    const Flight flight{*cell, order.flight.plan, order.flight.parityShards, flags};
    uint32_t pendingRepairs = 0;
    for (uint32_t block = 0; block < flight.plan.blocks; block++) {
        const ParityRun& run = order.blocks[block];
        if (run.count == 0) continue;
        addParityRun(lane, flight, block, run.firstRow, run.count, nullptr, nullptr,
                     &pendingRepairs, /*serveBetweenBatches=*/true);
    }
    flush();
    count(shared_.counters.repairShardsSent, pendingRepairs);
}

size_t ScreenSender::encodeShardHeader(const ScreenLane& lane, const Flight& flight,
                                       uint32_t shard) noexcept {
    return encodeShardHeaderInto(lane, flight, shard, message());
}

size_t ScreenSender::encodeShardHeaderInto(const ScreenLane& lane, const Flight& flight,
                                           uint32_t shard, std::span<uint8_t> dst) noexcept {
    const uint64_t nowUs = lane.clockUs(Clock::now());
    VideoHeader header;
    header.flags = flight.flags;
    header.capture10us = encodeTiming10us(flight.cell.captureWaitUs);
    header.frame = flight.cell.frame;
    header.refFrame = flight.cell.refFrame;
    header.frameBytes = flight.plan.frameBytes;
    header.dataShards = static_cast<uint16_t>(flight.plan.dataShards);
    header.parityShards = static_cast<uint16_t>(flight.parityShards);
    header.shard = static_cast<uint16_t>(shard);
    header.encode10us = encodeTiming10us(flight.cell.encodeUs);
    header.sendTimeUs = lowClock(nowUs);
    header.captureAgeUs = lane.ageUs(flight.cell.capturedAt, nowUs);
    return encodeVideoHeader(header, dst);
}

void ScreenSender::addData(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept {
    const size_t header = encodeShardHeader(lane, flight, shard);
    if (header == 0) return;
    const auto bytes =
        flight.cell.annexB().subspan(flight.plan.offsetOf(shard), flight.plan.bytesOf(shard));
    std::copy(bytes.begin(), bytes.end(), message().subspan(header).begin());
    add(lane, header + bytes.size());
}

void ScreenSender::addParity(ScreenLane& lane, const Flight& flight, uint32_t block,
                             uint32_t row) noexcept {
    addParityRun(lane, flight, block, row, 1U, nullptr, nullptr, nullptr, false);
}

void ScreenSender::addParityRun(ScreenLane& lane, const Flight& flight, uint32_t block,
                                uint32_t firstRow, uint32_t countRows, uint64_t* lastPacketNumber,
                                uint64_t* bytesSent, uint32_t* repairCounter,
                                bool serveBetweenBatches) noexcept {
    LaneSendState& send = lane.send.get();
    const std::optional<MediaAddress>& to = send.address.proven();
    if (!to || countRows == 0U) return;

    uint32_t done = 0U;
    while (done < countRows) {
        const size_t room = BATCH - batched_;
        const size_t chunk = std::min<size_t>(countRows - done, room);
        std::array<size_t, BATCH> headerLens{};
        std::array<std::span<uint8_t>, BATCH> outRows{};
        const size_t base = batched_;

        bool ok = true;
        for (size_t i = 0; i < chunk; i++) {
            const uint32_t row = firstRow + done + static_cast<uint32_t>(i);
            const std::span<uint8_t> msgBuf =
                std::span(buffers_[base + i])
                    .subspan(MEDIA_CLEAR_HEADER_BYTES, MEDIA_INNER_MAX_BYTES);
            const size_t hdr =
                encodeShardHeaderInto(lane, flight, flight.plan.parityShardAt(block, row), msgBuf);
            if (hdr == 0 || hdr + flight.plan.shardBytes > msgBuf.size()) {
                ok = false;
                break;
            }
            headerLens[i] = hdr;
            outRows[i] = msgBuf.subspan(hdr, flight.plan.shardBytes);
        }
        if (!ok || !writeParityRows(flight.plan, block, firstRow + done, flight.cell.annexB(),
                                    std::span(outRows).first(chunk), shared_.parityKernel)) {
            return;
        }

        for (size_t i = 0; i < chunk; i++) {
            const size_t msgBytes = headerLens[i] + flight.plan.shardBytes;
            const auto datagram =
                std::span(buffers_[base + i]).first(msgBytes + MEDIA_OVERHEAD_BYTES);
            const std::optional<uint64_t> number = send.sealer.seal(datagram);
            if (!number) {
                count(shared_.counters.datagramsNotSent);
                continue;
            }
            send.lastPacketNumber = *number;
            if (lastPacketNumber != nullptr) *lastPacketNumber = *number;
            if (bytesSent != nullptr) {
                *bytesSent += flight.plan.shardBytes + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
            }
            batch_[batched_] = {*to, datagram};
            batched_++;
            lane.status.bytesSent.fetch_add(datagram.size(), std::memory_order_relaxed);
            count(shared_.counters.bytesSent, datagram.size());
            if (repairCounter != nullptr) (*repairCounter)++;
        }
        if (batched_ == BATCH) {
            flush();
            if (repairCounter != nullptr) {
                count(shared_.counters.repairShardsSent, *repairCounter);
                *repairCounter = 0;
            }
            if (serveBetweenBatches) serveOthers(&lane, nullptr);
        }
        done += static_cast<uint32_t>(chunk);
    }
}

// ---- the batch -----------------------------------------------------------------------

std::span<uint8_t> ScreenSender::message() noexcept {
    return std::span(buffers_[batched_]).subspan(MEDIA_CLEAR_HEADER_BYTES, MEDIA_INNER_MAX_BYTES);
}

void ScreenSender::add(ScreenLane& lane, size_t messageBytes) noexcept {
    const std::optional<MediaAddress>& to = lane.send.get().address.proven();
    if (to) addTo(lane, *to, messageBytes);
}

void ScreenSender::addTo(ScreenLane& lane, const MediaAddress& to, size_t messageBytes) noexcept {
    if (messageBytes == 0) return;
    LaneSendState& send = lane.send.get();
    const auto datagram = std::span(buffers_[batched_]).first(messageBytes + MEDIA_OVERHEAD_BYTES);
    const std::optional<uint64_t> number = send.sealer.seal(datagram);
    if (!number) {
        count(shared_.counters.datagramsNotSent);
        return;
    }
    send.lastPacketNumber = *number;
    batch_[batched_] = {to, datagram};
    batched_++;
    lane.status.bytesSent.fetch_add(datagram.size(), std::memory_order_relaxed);
    count(shared_.counters.bytesSent, datagram.size());
    if (batched_ == BATCH) flush();
}

void ScreenSender::addRaw(const MediaAddress& to, std::span<const uint8_t> datagram,
                          CastLane* castStatusLane) noexcept {
    if (datagram.empty() || datagram.size() > MEDIA_DATAGRAM_MAX_BYTES) return;
    std::copy(datagram.begin(), datagram.end(), buffers_[batched_].begin());
    batch_[batched_] = {to, std::span(buffers_[batched_]).first(datagram.size())};
    batched_++;
    if (castStatusLane != nullptr) {
        castStatusLane->status.bytesSent.fetch_add(datagram.size(), std::memory_order_relaxed);
    }
    count(shared_.counters.bytesSent, datagram.size());
    if (batched_ == BATCH) flush();
}

void ScreenSender::flush() noexcept {
    size_t done = 0;
    std::optional<Clock::time_point> giveUpAt;
    while (done < batched_) {
        const auto rest = std::span(batch_).subspan(done, batched_ - done);
        const SendOutcome outcome = shared_.socket.send(rest);
        done += outcome.taken;
        if (outcome.taken != 0) stuck_ = false;
        count(shared_.counters.datagramsSent, outcome.taken - outcome.failed);
        count(shared_.counters.datagramsNotSent, outcome.failed);
        if (!outcome.full) continue;
        const auto now = Clock::now();
        if (outcome.taken != 0 || !giveUpAt) giveUpAt = now + NO_ROOM_LIMIT;
        // Once a wait was in vain, the rest of a large flight does not wait again.
        if (stuck_ || now >= *giveUpAt) {
            stuck_ = true;
            count(shared_.counters.datagramsNotSent, batched_ - done);
            break;
        }
        shared_.socket.waitForRoom(
            std::chrono::duration_cast<std::chrono::microseconds>(*giveUpAt - now));
    }
    batched_ = 0;
}

} // namespace satellite::screen
