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

uint32_t lowClock(uint64_t us) noexcept { return static_cast<uint32_t>(us & UINT32_MAX); }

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
        castSender_.turn(*cast);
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
    ScreenLane* lane = laneOf(in.streamId);
    return lane == nullptr || (lane != flying_ && !lane->send.get().repair);
}

bool ScreenSender::takeInbound(size_t limit) noexcept {
    for (size_t i = 0; i < limit; i++) {
        const LaneInbound* front = shared_.inbound.front();
        if (front == nullptr || !hearsNow(*front)) break;
        const LaneInbound in = *front;
        shared_.inbound.release();
        if (in.inboundKind == LaneInboundKind::CastStunReply) {
            CastLane* cast = castLaneOf(in.castId);
            if (cast != nullptr && in.stunReplyBytes > 0) {
                batch_.addRaw(in.from, std::span(in.stunReply).first(in.stunReplyBytes), cast);
            }
        } else if (in.inboundKind == LaneInboundKind::CastRtcp) {
            CastLane* cast = castLaneOf(in.castId);
            if (cast != nullptr) castSender_.hearRtcp(*cast, in);
        } else if (ScreenLane* lane = laneOf(in.streamId)) {
            hear(*lane, in);
        }
    }
    batch_.flush();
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
        castSender_.sendDtls(*cast);
        net::SrtpSession* sealer = cast->srtpSealer.load(std::memory_order_seq_cst);
        const MediaAddress to = cast->nominated.load(std::memory_order_acquire);
        if (sealer != nullptr && to.port != 0 && !cast->lost.load(std::memory_order_relaxed)) {
            castSender_.sendSound(*cast, *sealer, to);
        }
    }
    flying_ = nullptr;
    flyingCast_ = nullptr;
}

void ScreenSender::hear(ScreenLane& lane, const LaneInbound& in) noexcept {
    LaneSendState& send = lane.send.get();
    if (!send.life.accepts()) return;
    const bool newest = !send.newestHeard || in.packetNumber > *send.newestHeard;
    if (newest) send.newestHeard = in.packetNumber;
    const uint64_t nowUs = lane.clockUs(Clock::now());
    const uint64_t arrivedUs = lane.clockUs(in.arrivedAt);
    if (in.kind == MediaKind::ProbeAck) prove(lane, in, newest);
    const std::optional<MediaAddress>& proven = send.address.proven();
    if (!proven || proven == in.from) { apply(lane, send.life.onDatagram(arrivedUs)); }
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
        add(lane, encodePong(pong, batch_.message()));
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

void ScreenSender::prove(ScreenLane& lane, const LaneInbound& in, bool newest) noexcept {
    LaneSendState& send = lane.send.get();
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
    addTo(lane, to, encodeProbe(probe, datagramBytes - MEDIA_OVERHEAD_BYTES, batch_.message()));
    send.address.onProbeSent(to, probe, datagramBytes, lane.clockUs(Clock::now()));
}

// ---- one stream's turn --------------------------------------------------------------

void ScreenSender::turn(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    obey(lane);
    apply(lane, send.life.tick(lane.clockUs(Clock::now())));
    sendSound(lane);
    sendCursor(lane);
    if (const std::optional<RepairOrder> repair = std::exchange(send.repair, std::nullopt)) {
        sendRepair(lane, *repair);
    }
    send.askAgainUs.reset();
    if (LanePicture* picture = lane.picture.load(std::memory_order_seq_cst)) {
        if (picture->serial == send.pictureSerial) {
            continueFlight(lane, *picture);
            answerPicture(lane, *picture);
            orderPicture(lane, *picture);
        }
    }
    batch_.flush();
    publishStatus(lane);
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
            break;
        case LifeEffectKind::SendIdle: {
            IdleMessage idle;
            idle.state = effect.idleState;
            idle.newestFrame = send.pictureSerial != 0 ? send.lastFrame : 0;
            idle.sendTimeUs = lowClock(lane.clockUs(Clock::now()));
            add(lane, encodeIdle(idle, batch_.message()));
            break;
        }
        case LifeEffectKind::SendEnd:
            add(lane, encodeEnd({static_cast<uint8_t>(effect.reason)}, batch_.message()));
            break;
        case LifeEffectKind::Closed:
            batch_.flush();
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

// ---- sound & cursor ----------------------------------------------------------------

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
            const bool channelChanged =
                send.previousSoundChannels != 0U && packet->channels != send.previousSoundChannels;
            const bool redundant =
                !channelChanged && send.schedule.controller().redundantSound(nowUs);
            const auto previous =
                redundant ? send.previousSound.packet() : std::span<const uint8_t>{};
            const size_t bytes = encodeAudio(header, packet->packet(), previous, batch_.message());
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
    batch_.flush();
}

void ScreenSender::sendCursor(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    const bool live = send.life.state() == LifeState::Live && send.address.proven();
    while (const CursorPacket* pkt = lane.cursor.front()) {
        if (live) {
            const size_t bytes = encodeCursor(pkt->header, pkt->shapeChunk(), batch_.message());
            if (bytes != 0) add(lane, bytes);
        }
        lane.cursor.release();
    }
    batch_.flush();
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
    if (cell->refFrame != 0 && send.schedule.controller().keyframeAsked()) {
        send.orderedFrame = 0;
        count(shared_.counters.framesSkipped);
        picture.link.ring().take();
        return;
    }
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
        batch_.flush();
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
        PictureOrder pipelined =
            pictureOrderFrom(due.order, send.schedule.controller().bitsPerSecond());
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
    send.flightBytes = order.targetBytes + order.targetBytes / 4;
    picture.link.offer(pictureOrderFrom(order, send.schedule.controller().bitsPerSecond()));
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

void ScreenSender::leaveOut(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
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
    const uint32_t dataEnd = std::min(endShard, flight.plan.dataShards);
    for (; shard < dataEnd; shard++) {
        addData(lane, flight, shard);
        lastPacketNumber = send.lastPacketNumber;
        if (bytesSent != nullptr) {
            *bytesSent += flight.plan.bytesOf(shard) + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
        }
        if (serveBetweenBatches && batch_.size() == 0) serveOthers(&lane, nullptr);
    }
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
        batch_.flush();
        finishFlight(lane, picture, cell, flight.plan, flight.parityShards, startUs, send.orderedUs,
                     lastOfFlight, 0);
        return;
    }
    uint64_t bytesSent = 0;
    uint64_t lastOfFlight = 0;
    const uint32_t firstBurst = std::min(SendController::FIRST_BURST_DATAGRAMS, totalShards);
    sendShardRange(lane, flight, 0, firstBurst, lastOfFlight, &bytesSent,
                   /*serveBetweenBatches=*/false);
    batch_.flush();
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
    batch_.flush();
    count(shared_.counters.repairShardsSent, pendingRepairs);
}

size_t ScreenSender::encodeShardHeader(const ScreenLane& lane, const Flight& flight,
                                       uint32_t shard) noexcept {
    return encodeShardHeaderInto(lane, flight, shard, batch_.message());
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
    std::copy(bytes.begin(), bytes.end(), batch_.message().subspan(header).begin());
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
        const size_t room = batch_.room();
        const size_t chunk = std::min<size_t>(countRows - done, room);
        std::array<size_t, SenderBatch::BATCH> headerLens{};
        std::array<std::span<uint8_t>, SenderBatch::BATCH> outRows{};
        const size_t base = batch_.size();

        bool ok = true;
        for (size_t i = 0; i < chunk; i++) {
            const uint32_t row = firstRow + done + static_cast<uint32_t>(i);
            const std::span<uint8_t> msgBuf = batch_.slotBuffer(base + i).subspan(
                MEDIA_CLEAR_HEADER_BYTES, MEDIA_INNER_MAX_BYTES);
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
                batch_.slotBuffer(base + i).first(msgBytes + MEDIA_OVERHEAD_BYTES);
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
            batch_.pushSealed(*to, datagram);
            lane.status.bytesSent.fetch_add(datagram.size(), std::memory_order_relaxed);
            count(shared_.counters.bytesSent, datagram.size());
            if (repairCounter != nullptr) (*repairCounter)++;
        }
        if (batch_.full()) {
            batch_.flush();
            if (repairCounter != nullptr) {
                count(shared_.counters.repairShardsSent, *repairCounter);
                *repairCounter = 0;
            }
            if (serveBetweenBatches) serveOthers(&lane, nullptr);
        }
        done += static_cast<uint32_t>(chunk);
    }
}

void ScreenSender::add(ScreenLane& lane, size_t messageBytes) noexcept {
    const std::optional<MediaAddress>& to = lane.send.get().address.proven();
    if (to) addTo(lane, *to, messageBytes);
}

void ScreenSender::addTo(ScreenLane& lane, const MediaAddress& to, size_t messageBytes) noexcept {
    if (messageBytes == 0) return;
    LaneSendState& send = lane.send.get();
    const auto datagram = batch_.currentBuffer().first(messageBytes + MEDIA_OVERHEAD_BYTES);
    const std::optional<uint64_t> number = send.sealer.seal(datagram);
    if (!number) {
        count(shared_.counters.datagramsNotSent);
        return;
    }
    send.lastPacketNumber = *number;
    batch_.pushSealed(to, datagram);
    lane.status.bytesSent.fetch_add(datagram.size(), std::memory_order_relaxed);
    count(shared_.counters.bytesSent, datagram.size());
    if (batch_.full()) batch_.flush();
}

} // namespace satellite::screen
