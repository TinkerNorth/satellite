// SPDX-License-Identifier: LGPL-3.0-or-later

// PING: any bytes give a value or a refusal, and a value encodes back to the bytes
// it was read from.
#include "core/screen/media_wire.h"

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

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::span<const uint8_t> input(data, size);
    const auto ping = decodePing(input);
    if (!ping) return 0;
    std::array<uint8_t, PING_BYTES> again{};
    require(encodePing(*ping, again) == PING_BYTES);
    // The reserved bytes are not kept.
    constexpr size_t RESERVED_END = 4;
    require(std::equal(again.begin() + RESERVED_END, again.end(), input.begin() + RESERVED_END));
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_media_ping", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_media_ping", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
