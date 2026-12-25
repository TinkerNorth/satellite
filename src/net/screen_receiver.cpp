// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_receiver.h"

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
    const auto arrivedAt = ScreenLane::Clock::now();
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
    cell->streamId = lane->streamId;
    cell->packetNumber = opened->packetNumber;
    cell->arrivedAt = arrivedAt;
    cell->from = from;
    cell->datagramBytes = datagram.size();
    read(opened->inner, *cell);
    shared_.inbound.publish();
    shared_.sender.notify();
}

} // namespace satellite::screen
