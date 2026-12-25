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
    for (const auto& slot : shared_.table) {
        ScreenLane* lane = slot.load(std::memory_order_seq_cst);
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

// ---- what the viewer said ---------------------------------------------------------

bool ScreenSender::hearsNow(const LaneInbound& in) const noexcept {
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
        if (ScreenLane* lane = laneOf(in.streamId)) hear(*lane, in);
    }
    flush();
    return shared_.inbound.front() != nullptr;
}

void ScreenSender::serveOthers(const ScreenLane& flying) noexcept {
    flying_ = &flying;
    takeInbound(INBOUND_IN_A_FLIGHT);
    for (const auto& slot : shared_.table) {
        if (ScreenLane* lane = slot.load(std::memory_order_seq_cst)) sendSound(*lane);
    }
    flying_ = nullptr;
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
    // Sound first: a packet is small and would otherwise wait for a whole flight.
    sendSound(lane);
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

void ScreenSender::obey(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    const uint64_t nowUs = lane.clockUs(Clock::now());
    LanePicture* picture = lane.picture.load(std::memory_order_seq_cst);
    const uint32_t serial = picture != nullptr ? picture->serial : 0;
    if (serial != send.pictureSerial) {
        send.pictureSerial = serial;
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
    if (picture != nullptr) send.life.setPictureBlocked(picture->link.blocked());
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
            header.sendTimeUs = lowClock(nowUs);
            header.captureAgeUs = lane.ageUs(packet->capturedAt, nowUs);
            const bool redundant = send.schedule.controller().redundantSound(nowUs);
            const auto previous =
                redundant ? send.previousSound.packet() : std::span<const uint8_t>{};
            const size_t bytes = encodeAudio(header, packet->packet(), previous, message());
            if (bytes != 0) {
                add(lane, bytes);
                send.soundSeq++;
                send.previousSound = *packet;
                count(shared_.counters.soundPacketsSent);
            }
        }
        lane.sound.release();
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
    // One that arrives while nothing may be sent is dropped; its number is used
    // again, by the keyframe the viewer comes back to.
    if (send.life.state() == LifeState::Live && send.address.proven()) {
        lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
        sendFrame(lane, picture, *cell);
        return;
    }
    count(shared_.counters.framesSkipped);
    lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
    picture.link.ring().take();
}

void ScreenSender::continueFlight(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    if (!send.pacedFlight) return;
    const PictureRing::Cell* cell = picture.link.ring().next();
    if (cell == nullptr || send.life.state() != LifeState::Live || !send.address.proven()) {
        send.pacedFlight.reset();
        send.deferredReport.reset();
        if (cell != nullptr) picture.link.ring().take();
        count(shared_.counters.framesSkipped);
        return;
    }
    while (send.pacedFlight && Clock::now() >= send.pacedFlight->nextBurstAt) {
        LaneSendState::PacedFlight& pf = *send.pacedFlight;
        const Flight flight{*cell, pf.plan, pf.parityShards, pf.flags};
        const uint32_t totalShards = pf.plan.dataShards + pf.parityShards;
        const uint32_t burstEnd =
            std::min(pf.nextShard + SendController::PACE_BURST_DATAGRAMS, totalShards);
        for (; pf.nextShard < burstEnd; pf.nextShard++) {
            sendShard(lane, flight, pf.nextShard);
            pf.lastPacketNumber = send.lastPacketNumber;
            const uint32_t payload = pf.nextShard < pf.plan.dataShards
                                         ? pf.plan.bytesOf(pf.nextShard)
                                         : pf.plan.shardBytes;
            pf.bytesSent += payload + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
        }
        flush();
        if (pf.nextShard >= totalShards) {
            const LaneSendState::PacedFlight done = pf;
            send.pacedFlight.reset();
            finishFlight(lane, picture, *cell, done.plan, done.parityShards, done.startUs,
                         done.lastPacketNumber, done.paceBps);
            return;
        }
        pf.nextBurstAt = pf.startAt + std::chrono::microseconds(
                                          SendController::flightOffsetUs(pf.bytesSent, pf.paceBps));
        serveOthers(lane);
    }
}

void ScreenSender::orderPicture(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    const auto none = [&] {
        if (picture.link.withdraw()) send.orderedFrame = 0;
    };
    if (send.life.state() != LifeState::Live || send.schedule.controller().encoderFailed() ||
        send.pacedFlight) {
        return none();
    }
    const uint64_t nowUs = lane.clockUs(Clock::now());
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

void ScreenSender::refuse(ScreenLane& lane, LanePicture& picture,
                          SendController::Refused why) noexcept {
    SendController& controller = lane.send.get().schedule.controller();
    controller.onFrameRefused(why, lane.clockUs(Clock::now()));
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

void ScreenSender::sizeSendBuffer() noexcept {
    size_t wanted = 0;
    for (const auto& slot : shared_.table) {
        ScreenLane* lane = slot.load(std::memory_order_seq_cst);
        if (lane != nullptr) wanted += 2 * lane->send.get().flightBytes;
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

void ScreenSender::finishFlight(ScreenLane& lane, LanePicture& picture,
                                const PictureRing::Cell& cell, const ShardPlan& plan,
                                uint32_t parityShards, uint64_t startUs, uint64_t lastPacketNumber,
                                uint64_t paceBps) noexcept {
    LaneSendState& send = lane.send.get();
    SentFlight sent;
    sent.frame = cell.frame;
    sent.refFrame = cell.refFrame;
    sent.plan = plan;
    sent.parityShards = parityShards;
    sent.firstSendUs = startUs;
    sent.lastPacketNumber = lastPacketNumber;
    sent.paceBps = paceBps;
    send.schedule.onFrameSent(sent, cell.changed, send.orderedUs, lane.clockUs(cell.capturedAt));
    send.lastFrame = cell.frame;
    const uint64_t sentUs = lane.clockUs(Clock::now());
    send.life.onFrameSent(sentUs);
    const uint32_t datagrams = flight.plan.dataShards + flight.parityShards;
    lane.status.sentFrames.onFrameSent(
        sentUs, flight.plan.frameBytes + flight.parityShards * flight.plan.shardBytes +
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
    const bool keyframe = cell.refFrame == 0;
    Flight flight{cell, planFrame(cell.size, shardLimit), 0,
                  keyframe ? VIDEO_FLAG_KEYFRAME : uint8_t{0}};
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
        for (uint32_t shard = 0; shard < totalShards; shard++) {
            sendShard(lane, flight, shard);
            lastOfFlight = send.lastPacketNumber;
            if (batched_ == 0) serveOthers(lane);
        }
        flush();
        finishFlight(lane, picture, cell, flight.plan, flight.parityShards, startUs, lastOfFlight,
                     0);
        return;
    }
    uint64_t bytesSent = 0;
    uint64_t lastOfFlight = 0;
    const uint32_t firstBurst = std::min(SendController::FIRST_BURST_DATAGRAMS, totalShards);
    for (uint32_t shard = 0; shard < firstBurst; shard++) {
        sendShard(lane, flight, shard);
        lastOfFlight = send.lastPacketNumber;
        const uint32_t payload =
            shard < flight.plan.dataShards ? flight.plan.bytesOf(shard) : flight.plan.shardBytes;
        bytesSent += payload + MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES;
    }
    flush();
    LaneSendState::PacedFlight paced;
    paced.plan = flight.plan;
    paced.parityShards = flight.parityShards;
    paced.flags = flight.flags;
    paced.nextShard = firstBurst;
    paced.bytesSent = bytesSent;
    paced.paceBps = paceBps;
    paced.startUs = startUs;
    paced.startAt = startAt;
    paced.nextBurstAt =
        startAt + std::chrono::microseconds(SendController::flightOffsetUs(bytesSent, paceBps));
    paced.lastPacketNumber = lastOfFlight;
    send.pacedFlight = paced;
    serveOthers(lane);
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
    uint8_t flags = VIDEO_FLAG_REPAIR;
    if (cell->refFrame == 0) {
        flags = bits::lowByte(bits::u32(VIDEO_FLAG_REPAIR) | VIDEO_FLAG_KEYFRAME);
    }
    const Flight flight{*cell, order.flight.plan, order.flight.parityShards, flags};
    for (uint32_t block = 0; block < flight.plan.blocks; block++) {
        const ParityRun& run = order.blocks[block];
        for (uint32_t i = 0; i < run.count; i++) {
            addParity(lane, flight, block, run.firstRow + i);
            count(shared_.counters.repairShardsSent);
            if (batched_ == 0) serveOthers(lane);
        }
    }
    flush();
}

size_t ScreenSender::encodeShardHeader(const ScreenLane& lane, const Flight& flight,
                                       uint32_t shard) noexcept {
    const uint64_t nowUs = lane.clockUs(Clock::now());
    VideoHeader header;
    header.flags = flight.flags;
    header.frame = flight.cell.frame;
    header.refFrame = flight.cell.refFrame;
    header.frameBytes = flight.plan.frameBytes;
    header.dataShards = static_cast<uint16_t>(flight.plan.dataShards);
    header.parityShards = static_cast<uint16_t>(flight.parityShards);
    header.shard = static_cast<uint16_t>(shard);
    header.sendTimeUs = lowClock(nowUs);
    header.captureAgeUs = lane.ageUs(flight.cell.capturedAt, nowUs);
    return encodeVideoHeader(header, message());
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
    const size_t header = encodeShardHeader(lane, flight, flight.plan.parityShardAt(block, row));
    if (header == 0) return;
    const std::array<std::span<uint8_t>, 1> out{message().subspan(header, flight.plan.shardBytes)};
    if (!writeParityRows(flight.plan, block, row, flight.cell.annexB(), out,
                         shared_.parityKernel)) {
        return;
    }
    add(lane, header + flight.plan.shardBytes);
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
