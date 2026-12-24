// SPDX-License-Identifier: LGPL-3.0-or-later

// REPORT, and what the sender does with it: whatever a client claims to have seen,
// every number the sender uses stays inside its limits.
#include "core/screen/media_wire.h"
#include "core/screen/send_controller.h"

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

constexpr uint64_t FLOOR_BPS = 2'000'000;
constexpr uint64_t CAP_BPS = 100'000'000;
constexpr uint32_t FRAME_INTERVAL_US = 16'666;
constexpr uint32_t FRAMES_SENT = 6;
constexpr uint32_t FRAME_BYTES = 300'000;

SendLimits harnessLimits() {
    SendLimits limits;
    limits.bitrate = {FRAME_INTERVAL_US, 30'000'000, FLOOR_BPS, CAP_BPS};
    limits.maxReferenceDistance = 8;
    return limits;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const auto report = decodeReport(std::span<const uint8_t>(data, size));
    if (!report) return 0;
    std::array<uint8_t, REPORT_MAX_BYTES> again{};
    const size_t bytes = encodeReport(*report, again);
    require(bytes != 0 && bytes <= size);

    SendController controller(harnessLimits());
    uint64_t nowUs = 0;
    for (uint32_t frame = 1; frame <= FRAMES_SENT; frame++, nowUs += FRAME_INTERVAL_US) {
        SentFlight flight;
        flight.frame = frame;
        flight.refFrame = frame - 1;
        flight.plan = planFrame(FRAME_BYTES, SHARD_LIMIT_START);
        flight.parityShards = controller.parityShards(flight.plan, nowUs);
        flight.firstSendUs = nowUs;
        controller.onFlightStarted(flight);
        controller.onFlightLeft();
    }
    // Twice: the second is measured against the first, and may find a repair late.
    for (uint64_t number = 0; number < 2; number++, nowUs += FRAME_INTERVAL_US) {
        if (const auto repair = controller.onReport(*report, number, nowUs)) {
            for (uint32_t block = 0; block < repair->flight.plan.blocks; block++) {
                const ParityRun& run = repair->blocks[block];
                require(run.firstRow + run.count <= repair->flight.plan.blockParityRows(block));
            }
        }
        require(controller.bitsPerSecond() >= FLOOR_BPS && controller.bitsPerSecond() <= CAP_BPS);
        const FrameOrder order = controller.nextFrame(MEDIA_DATAGRAM_START_BYTES, nowUs);
        require(order.frame == FRAMES_SENT + 1 && order.refFrame < order.frame);
        require(order.targetBytes != 0 && order.targetBytes <= order.maxBytes);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_media_report", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_media_report", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
