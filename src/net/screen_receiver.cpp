// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_receiver.h"

#include <algorithm>

namespace satellite::screen {

namespace {

// Reads what the kinds of the way up carry. A kind this host does not know, or one
// it cannot read, still says that the viewer is there.
void read(std::span<const uint8_t> inner, LaneInbound& out) noexcept {
    out.kind = MediaKind::Unknown;
    if (const auto ping = decodePing(inner)) {
        out.kind = MediaKind::Ping;
        out.ping = *ping;
    } else if (const auto report = decodeReport(inner)) {
        out.kind = MediaKind::Report;
        out.report = *report;
    } else if (const auto ack = decodeProbeAck(inner)) {
        out.kind = MediaKind::ProbeAck;
        out.probeAck = *ack;
    }
}

} // namespace

void ScreenReceiver::run() noexcept {
    while (true) {
        IncomingDatagram in;
        const ReceiveOutcome outcome = shared_.socket.receive(buffer_, in);
        if (outcome == ReceiveOutcome::Closing) return;
        if (outcome == ReceiveOutcome::Nothing) continue;
        shared_.pass.enter();
        take(std::span(buffer_).first(in.bytes), in.from);
        shared_.pass.leave();
    }
}

void ScreenReceiver::take(std::span<uint8_t> datagram, const MediaAddress& from) noexcept {
    if (datagram.empty()) return count(shared_.counters.refusedMalformed);
    const auto arrivedAt = ScreenLane::Clock::now();
    // RFC 7983 §7 first-byte demultiplexing:
    //   0..3     STUN (Cast ICE-lite)
    //   20..63   DTLS (Cast handshake & alerts -> handed off to ScreenWorker)
    //   128..191 SRTCP (Cast feedback; rtcp-mux PT 192..223)
    //   192..255 Native Protocol 6 media lane (stream IDs have top 2 bits set)
    const uint8_t first = datagram[0];
    if (first <= 3U) {
        takeCastStun(datagram, from, arrivedAt);
        return;
    }
    if (first >= 20U && first <= 63U) {
        takeCastDtls(datagram, from);
        return;
    }
    if (first >= 128U && first <= 191U) {
        takeCastSrtcp(datagram, from, arrivedAt);
        return;
    }
    if (first >= 192U) {
        takeNative(datagram, from, arrivedAt);
        return;
    }
    count(shared_.counters.refusedMalformed);
}

void ScreenReceiver::takeNative(std::span<uint8_t> datagram, const MediaAddress& from,
                                ScreenLane::Clock::time_point arrivedAt) noexcept {
    const std::optional<ClearHeader> header = decodeClearHeader(datagram);
    if (!header) return count(shared_.counters.refusedMalformed);
    ScreenLane* lane = nullptr;
    for (const auto& slot : shared_.table) {
        ScreenLane* candidate = slot.load(std::memory_order_seq_cst);
        if (candidate != nullptr && candidate->streamId == header->streamId) lane = candidate;
    }
    if (lane == nullptr) return count(shared_.counters.refusedUnknownStream);
    MediaOpener& opener = lane->opener.get();
    if (!opener.window().fresh(header->packetNumber)) return count(shared_.counters.refusedReplay);
    const std::optional<OpenedDatagram> opened = opener.open(datagram);
    if (!opened) return count(shared_.counters.refusedTag);
    count(shared_.counters.datagramsReceived);
    LaneInbound* cell = shared_.inbound.claim();
    if (cell == nullptr) return count(shared_.counters.refusedNoRoom);
    cell->inboundKind = LaneInboundKind::Native;
    cell->streamId = lane->streamId;
    cell->packetNumber = opened->packetNumber;
    cell->arrivedAt = arrivedAt;
    cell->from = from;
    cell->datagramBytes = datagram.size();
    read(opened->inner, *cell);
    shared_.inbound.publish();
    shared_.sender.notify();
}

void ScreenReceiver::takeCastStun(std::span<const uint8_t> datagram, const MediaAddress& from,
                                  ScreenLane::Clock::time_point arrivedAt) noexcept {
    if (datagram.size() < cast::STUN_HEADER_BYTES) return count(shared_.counters.refusedMalformed);
    CastLane* lane = shared_.cast.load(std::memory_order_seq_cst);
    if (lane == nullptr) return count(shared_.counters.refusedUnknownStream);
    const uint64_t nowUs = lane->clockUs(arrivedAt);
    std::array<uint8_t, cast::STUN_RESPONSE_MAX_BYTES> reply{};
    const cast::IceLite::Outcome out =
        lane->ice.get().onBindingRequest(datagram, from, nowUs, reply);
    if (!out.valid || out.responseBytes == 0) return count(shared_.counters.refusedTag);

    count(shared_.counters.datagramsReceived);
    lane->lastStunUs.store(nowUs, std::memory_order_release);
    if (out.nominatedChanged) {
        lane->nominated.store(from, std::memory_order_release);
        lane->status.sendsTo.store(from, std::memory_order_release);
        lane->status.opened.store(true, std::memory_order_relaxed);
        if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
    }

    LaneInbound* cell = shared_.inbound.claim();
    if (cell == nullptr) return count(shared_.counters.refusedNoRoom);
    cell->inboundKind = LaneInboundKind::CastStunReply;
    cell->castId = lane->id;
    cell->arrivedAt = arrivedAt;
    cell->from = from;
    cell->datagramBytes = datagram.size();
    cell->stunReply = reply;
    cell->stunReplyBytes = out.responseBytes;
    shared_.inbound.publish();
    shared_.sender.notify();
}

void ScreenReceiver::takeCastDtls(std::span<const uint8_t> datagram,
                                  const MediaAddress& from) noexcept {
    if (datagram.size() < 13 || datagram.size() > DtlsDatagram::MAX_BYTES) {
        return count(shared_.counters.refusedMalformed);
    }
    CastLane* lane = shared_.cast.load(std::memory_order_seq_cst);
    if (lane == nullptr) return count(shared_.counters.refusedUnknownStream);
    if (!lane->ice.get().acceptsPeer(from)) return count(shared_.counters.refusedUnknownStream);
    DtlsDatagram* cell = lane->dtlsInbound.claim();
    if (cell == nullptr) return count(shared_.counters.refusedNoRoom);
    std::copy(datagram.begin(), datagram.end(), cell->bytes.begin());
    cell->size = static_cast<uint16_t>(datagram.size());
    lane->dtlsInbound.publish();
    count(shared_.counters.datagramsReceived);
    if (shared_.changed.wake != nullptr) shared_.changed.wake(shared_.changed.target);
}

void ScreenReceiver::takeCastSrtcp(std::span<uint8_t> datagram, const MediaAddress& from,
                                   ScreenLane::Clock::time_point arrivedAt) noexcept {
    if (!cast::isRtcpPacket(datagram)) return count(shared_.counters.refusedMalformed);
    CastLane* lane = shared_.cast.load(std::memory_order_seq_cst);
    if (lane == nullptr) return count(shared_.counters.refusedUnknownStream);
    if (!lane->ice.get().acceptsPeer(from)) return count(shared_.counters.refusedUnknownStream);
    net::SrtpSession* opener = lane->srtcpOpener.load(std::memory_order_acquire);
    if (opener == nullptr) return count(shared_.counters.refusedTag);
    const size_t plainLen = opener->unprotectRtcp(datagram, datagram.size());
    if (plainLen == 0) return count(shared_.counters.refusedTag);

    count(shared_.counters.datagramsReceived);
    LaneInbound* cell = shared_.inbound.claim();
    if (cell == nullptr) return count(shared_.counters.refusedNoRoom);
    if (!cast::decodeCompoundRtcp(datagram.first(plainLen), cell->rtcp)) {
        return count(shared_.counters.refusedMalformed);
    }
    cell->inboundKind = LaneInboundKind::CastRtcp;
    cell->castId = lane->id;
    cell->arrivedAt = arrivedAt;
    cell->from = from;
    cell->datagramBytes = datagram.size();
    shared_.inbound.publish();
    shared_.sender.notify();
}

} // namespace satellite::screen
