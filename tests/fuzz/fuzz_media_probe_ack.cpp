// SPDX-License-Identifier: LGPL-3.0-or-later

// PROBE_ACK, and what it does to a stream: a whole message is read the same whatever
// follows it, an address is proven only by the token a PROBE took there, and whatever
// a client claims arrived, the host never sends a datagram larger than the lane's
// largest.
#include "core/screen/media_wire.h"
#include "core/screen/proven_address.h"
#include "core/screen/stream_life.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace satellite::screen;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

void proveWith(const ProbeAckMessage& ack) {
    // The seeds hold both sorts: right_token.bin has this one.
    ProbeMessage probe;
    probe.probeId = ack.probeId;
    probe.token.fill(0xA5);
    const MediaAddress offered{0x0100007F, 9880};
    const MediaAddress other{0x0100007F, 9881};
    constexpr size_t SENT = MEDIA_DATAGRAM_MAX_BYTES;
    ProvenAddress address(offered);
    address.onProbeSent(offered, probe, SENT, 0);
    require(!address.onProbeAck(other, ack, 1));
    require(!address.proven());
    const auto proof = address.onProbeAck(offered, ack, 1);
    require(proof.has_value() == address.proven().has_value());
    if (ack.token != probe.token) {
        require(!proof);
        return;
    }
    // More than was sent is what no viewer can have received.
    require(!proof || (proof->moved && proof->datagramBytes <= SENT));
    require(!address.onProbeAck(offered, ack, 2));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::span<const uint8_t> input(data, size);
    const auto ack = decodeProbeAck(input);
    if (!ack) return 0;
    std::array<uint8_t, PROBE_ACK_BYTES> again{};
    require(encodeProbeAck(*ack, again) == PROBE_ACK_BYTES && size >= PROBE_ACK_BYTES);
    // The reserved byte is not kept.
    constexpr size_t RESERVED_END = 2;
    require(std::equal(again.begin() + RESERVED_END, again.end(), input.begin() + RESERVED_END));
    constexpr uint32_t FRAME_INTERVAL_US = 16'666;
    StreamLife life(true, FRAME_INTERVAL_US);
    require(!life.onProven(0).empty());
    require(!life.tick(0).empty());
    life.onProbeAck(ack->probeId, ack->datagramBytes);
    require(life.datagramLimit() >= MEDIA_DATAGRAM_START_BYTES);
    require(life.datagramLimit() <= MEDIA_DATAGRAM_MAX_BYTES);
    proveWith(*ack);
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_media_probe_ack", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_media_probe_ack", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
