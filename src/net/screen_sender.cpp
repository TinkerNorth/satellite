// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_sender.h"

#include "core/bits.h"
#include "core/screen/frame_parity.h"

#include <algorithm>
#include <thread>

namespace satellite::screen {

namespace {

constexpr double MILLION = 1'000'000.0;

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
    takeInbound();
    std::optional<Clock::time_point> next;
    for (const auto& slot : shared_.table) {
        ScreenLane* lane = slot.load(std::memory_order_seq_cst);
        if (lane == nullptr) continue;
        turn(*lane);
        Clock::time_point due = Clock::now() + LONGEST_WAIT;
        if (const std::optional<uint64_t> dueUs = lane->send.get().life.nextDueUs()) {
            due = std::min(due, lane->startedAt + std::chrono::microseconds(*dueUs));
        }
        next = next ? std::min(*next, due) : due;
    }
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

void ScreenSender::takeInbound() noexcept {
    while (const LaneInbound* in = shared_.inbound.front()) {
        if (ScreenLane* lane = laneOf(in->streamId)) hear(*lane, *in);
        shared_.inbound.release();
    }
    flush();
}

void ScreenSender::hear(ScreenLane& lane, const LaneInbound& in) noexcept {
    LaneSendState& send = lane.send.get();
    if (!send.life.accepts()) return;
    // The receive thread already refused what is forged or repeated; the packet
    // number settles which of the rest is newest.
    if (!send.newestHeard || in.packetNumber > *send.newestHeard) {
        send.newestHeard = in.packetNumber;
        send.viewer = in.from;
    }
    lane.status.opened.store(true, std::memory_order_relaxed);
    const uint64_t arrivedUs = lane.clockUs(in.arrivedAt);
    apply(lane, send.life.onDatagram(arrivedUs));
    if (in.kind == MediaKind::Ping) {
        PongMessage pong;
        pong.seq = in.ping.seq;
        pong.clientTimeUs = in.ping.clientTimeUs;
        pong.hostReceiveUs = arrivedUs;
        pong.hostSendUs = lane.clockUs(Clock::now());
        add(lane, encodePong(pong, message()));
    } else if (in.kind == MediaKind::ProbeAck) {
        send.life.onProbeAck(in.probeAck);
    } else if (in.kind == MediaKind::Report) {
        count(shared_.counters.reportsReceived);
        const uint64_t nowUs = lane.clockUs(Clock::now());
        const auto repair = send.controller.onReport(in.report, in.packetNumber, nowUs);
        if (repair) sendRepair(lane, *repair);
        if (send.controller.largeDatagramsVanish()) send.life.onLargeDatagramsVanish(nowUs);
    }
}

// ---- one stream's turn --------------------------------------------------------------

void ScreenSender::turn(ScreenLane& lane) noexcept {
    LaneSendState& send = lane.send.get();
    obey(lane);
    apply(lane, send.life.tick(lane.clockUs(Clock::now())));
    // Sound first: a packet is small and would otherwise wait for a whole flight.
    sendSound(lane);
    if (LanePicture* picture = lane.picture.load(std::memory_order_seq_cst)) {
        // obey() ran before this load, so a picture that came in between is taken up
        // at the next turn, which its notify already asked for.
        if (picture->serial == send.pictureSerial) {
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
        if (picture != nullptr) {
            send.controller = SendController(picture->limits, send.lastFrame);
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
            add(lane, encodeProbe({effect.probeId}, effect.datagramBytes - MEDIA_OVERHEAD_BYTES,
                                  message()));
            break;
        case LifeEffectKind::StartMedia:
            send.controller.restart();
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
            // An address nothing was heard from gets the knock and no more.
            if (!send.newestHeard) break;
            add(lane, encodeEnd({static_cast<uint8_t>(effect.reason)}, message()));
            break;
        case LifeEffectKind::Closed:
            flush();
            lane.status.closed.store(static_cast<uint8_t>(effect.reason),
                                     std::memory_order_release);
            if (shared_.closed.wake != nullptr) shared_.closed.wake(shared_.closed.target);
            break;
        }
    }
}

void ScreenSender::publishStatus(ScreenLane& lane) noexcept {
    const LaneSendState& send = lane.send.get();
    const uint64_t nowUs = lane.clockUs(Clock::now());
    lane.status.bitsPerSecond.store(send.pictureSerial != 0 ? send.controller.bitsPerSecond() : 0,
                                    std::memory_order_relaxed);
    lane.status.roundTripUs.store(send.controller.roundTripUs().value_or(0),
                                  std::memory_order_relaxed);
    lane.status.lossPerMillion.store(
        static_cast<uint32_t>(send.controller.lossRate(nowUs) * MILLION),
        std::memory_order_relaxed);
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
            header.captureAgeUs = lowClock(nowUs - lane.clockUs(packet->capturedAt));
            const bool redundant = send.controller.redundantSound(nowUs);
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
    switch (picture.link.answer()) {
    case PictureLink::Answer::None:
        return;
    case PictureLink::Answer::Cannot:
        send.controller.restart();
        return;
    case PictureLink::Answer::TooLarge:
        send.controller.onFrameTooLarge();
        count(shared_.counters.framesSkipped);
        return;
    case PictureLink::Answer::Picture:
        break;
    }
    const PictureRing::Cell* cell = picture.link.ring().next();
    if (cell == nullptr) return;
    // One that arrives while nothing may be sent is dropped; its number is used
    // again, by the keyframe the viewer comes back to.
    if (send.life.state() == LifeState::Live) {
        sendFrame(lane, *cell);
    } else {
        count(shared_.counters.framesSkipped);
    }
    lane.status.encodeUs.store(cell->encodeUs, std::memory_order_relaxed);
    picture.link.ring().take();
}

void ScreenSender::orderPicture(ScreenLane& lane, LanePicture& picture) noexcept {
    LaneSendState& send = lane.send.get();
    if (send.life.state() != LifeState::Live) {
        picture.link.withdraw();
        return;
    }
    const FrameOrder order =
        send.controller.nextFrame(send.life.datagramLimit(), lane.clockUs(Clock::now()));
    if (order.kind == FrameKind::Skip) {
        picture.link.withdraw();
        return;
    }
    picture.link.offer(orderFrom(order, send.controller.bitsPerSecond()));
}

void ScreenSender::sendFrame(ScreenLane& lane, const PictureRing::Cell& cell) noexcept {
    LaneSendState& send = lane.send.get();
    const auto shardLimit = static_cast<uint32_t>(send.life.datagramLimit() - MEDIA_OVERHEAD_BYTES -
                                                  VIDEO_HEADER_BYTES);
    const uint64_t startUs = lane.clockUs(Clock::now());
    const bool keyframe = cell.refFrame == 0;
    Flight flight{cell, planFrame(cell.size, shardLimit), 0,
                  keyframe ? VIDEO_FLAG_KEYFRAME : uint8_t{0}};
    if (!flight.plan.valid()) {
        send.controller.onFrameTooLarge();
        count(shared_.counters.framesSkipped);
        return;
    }
    flight.parityShards = send.controller.parityShards(flight.plan, startUs);
    for (uint32_t shard = 0; shard < flight.plan.dataShards; shard++) addData(lane, flight, shard);
    for (uint32_t p = 0; p < flight.parityShards; p++) {
        const uint32_t shard = flight.plan.dataShards + p;
        addParity(lane, flight, flight.plan.blockOf(shard), flight.plan.rowOf(shard));
    }
    flush();

    SentFlight sent;
    sent.frame = cell.frame;
    sent.refFrame = cell.refFrame;
    sent.plan = flight.plan;
    sent.parityShards = flight.parityShards;
    sent.firstSendUs = startUs;
    sent.lastPacketNumber = lastPacketNumber_;
    send.controller.onFlightStarted(sent);
    send.controller.onFlightLeft();
    send.lastFrame = cell.frame;
    send.life.onFrameSent(lane.clockUs(Clock::now()));

    count(shared_.counters.framesSent);
    count(shared_.counters.parityShardsSent, flight.parityShards);
    if (keyframe) count(shared_.counters.keyframesSent);
    lane.status.framesSent.fetch_add(1, std::memory_order_relaxed);
}

void ScreenSender::sendRepair(ScreenLane& lane, const RepairOrder& order) noexcept {
    LaneSendState& send = lane.send.get();
    LanePicture* picture = lane.picture.load(std::memory_order_seq_cst);
    const PictureRing::Cell* cell = picture != nullptr && picture->serial == send.pictureSerial
                                        ? picture->link.ring().kept(order.flight.frame)
                                        : nullptr;
    if (cell == nullptr || cell->size != order.flight.plan.frameBytes) {
        send.controller.restart();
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
    header.captureAgeUs = lowClock(nowUs - lane.clockUs(flight.cell.capturedAt));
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
    if (messageBytes == 0) return;
    LaneSendState& send = lane.send.get();
    const auto datagram = std::span(buffers_[batched_]).first(messageBytes + MEDIA_OVERHEAD_BYTES);
    const std::optional<uint64_t> number = send.sealer.seal(datagram);
    if (!number) {
        count(shared_.counters.datagramsNotSent);
        return;
    }
    lastPacketNumber_ = *number;
    batch_[batched_] = {send.viewer, datagram};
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
        std::this_thread::yield();
    }
    batched_ = 0;
}

} // namespace satellite::screen
