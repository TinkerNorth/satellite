// SPDX-License-Identifier: LGPL-3.0-or-later

// The parameter sets of a keyframe, which come from an encoder this project did not
// write: any bytes give a finding, and nothing behind the picture changes it.
#include "core/screen/stream_headers.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

using namespace satellite::screen;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

struct Codec {
    VideoCodec codec;
    std::array<uint8_t, 6> picture; // a start code and the first bytes of a keyframe's slice
};
constexpr std::array<Codec, 2> CODECS = {{
    {VideoCodec::H264, {0, 0, 1, 0x65, 0x88, 0x84}},
    {VideoCodec::Hevc, {0, 0, 1, 0x26, 0x01, 0xAF}},
}};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::span<const uint8_t> input(data, size);
    for (const Codec& codec : CODECS) {
        const Reordering found = whatReordering(codec.codec, input);
        require(reorderingName(found)[0] != '\0');
        std::vector<uint8_t> unit(input.begin(), input.end());
        unit.insert(unit.end(), codec.picture.begin(), codec.picture.end());
        const Reordering inFront = whatReordering(codec.codec, unit);
        unit.insert(unit.end(), input.begin(), input.end());
        require(whatReordering(codec.codec, unit) == inFront);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_media_headers", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_media_headers", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
