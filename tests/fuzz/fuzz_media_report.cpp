// SPDX-License-Identifier: LGPL-3.0-or-later

// REPORT, and what the sender does with it: whatever a client claims to have seen,
// every number the sender uses stays inside its limits, and the sender is never asked
// to look again at a time that has passed.
#include "core/screen/frame_schedule.h"
#include "core/screen/media_wire.h"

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

    FrameSchedule schedule(harnessLimits(), 0, {});
    SendController& controller = schedule.controller();
    uint64_t nowUs = 0;
    schedule.start(nowUs, 1'000);
    uint64_t packet = 0;
    for (uint32_t frame = 1; frame <= FRAMES_SENT; frame++, nowUs += FRAME_INTERVAL_US) {
        SentFlight flight;
        flight.frame = frame;
        flight.refFrame = frame - 1;
        flight.plan = planFrame(FRAME_BYTES, SHARD_LIMIT_START);
        flight.parityShards = controller.parityShards(flight.plan, nowUs);
        flight.firstSendUs = nowUs;
        packet += flight.plan.dataShards + flight.parityShards;
        flight.lastPacketNumber = packet;
        // The last two show no change, as on a screen that stops.
        schedule.onFrameSent(flight, frame + 2 <= FRAMES_SENT, nowUs, nowUs);
    }
    // Twice: the second is measured against the first, and may find a repair late.
    for (uint64_t number = 0; number < 2; number++, nowUs += FRAME_INTERVAL_US) {
        if (const auto repair = schedule.onReport(*report, number, nowUs)) {
            for (uint32_t block = 0; block < repair->flight.plan.blocks; block++) {
                const ParityRun& run = repair->blocks[block];
                require(run.firstRow + run.count <= repair->flight.plan.blockParityRows(block));
            }
        }
        require(controller.bitsPerSecond() >= FLOOR_BPS && controller.bitsPerSecond() <= CAP_BPS);
        const FrameOrder order = controller.nextFrame(MEDIA_DATAGRAM_START_BYTES, nowUs);
        require(order.frame == FRAMES_SENT + 1 && order.refFrame < order.frame);
        require(order.targetBytes != 0 && order.targetBytes <= order.maxBytes);
        require(schedule.pace().intervalUs() >= FRAME_INTERVAL_US);
    }
    for (int look = 0; look < 64; look++) {
        const FrameSchedule::Due due = schedule.due(MEDIA_DATAGRAM_START_BYTES, false, nowUs);
        require(!due.askAgainUs || *due.askAgainUs > nowUs);
        require(due.order.kind == FrameKind::Skip || due.order.frame == FRAMES_SENT + 1);
        nowUs = due.askAgainUs.value_or(nowUs + FRAME_INTERVAL_US);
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
