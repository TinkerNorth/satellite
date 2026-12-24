// SPDX-License-Identifier: LGPL-3.0-or-later

// PROBE_ACK, and what it does to a stream: whatever a client claims arrived, the
// host never sends a datagram larger than the lane's largest.
#include "core/screen/media_wire.h"
#include "core/screen/stream_life.h"

#include <cstdint>
#include <cstdlib>
#include <span>

using namespace satellite::screen;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const auto ack = decodeProbeAck(std::span<const uint8_t>(data, size));
    if (!ack) return 0;
    require(size == PROBE_ACK_BYTES);
    constexpr uint32_t FRAME_INTERVAL_US = 16'666;
    StreamLife life(true, FRAME_INTERVAL_US);
    require(life.onDatagram(0).size() == 1);
    const LifeEffects probed = life.tick(0);
    require(!probed.empty());
    life.onProbeAck(*ack);
    require(life.datagramLimit() >= MEDIA_DATAGRAM_START_BYTES);
    require(life.datagramLimit() <= MEDIA_DATAGRAM_MAX_BYTES);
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
