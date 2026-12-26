// SPDX-License-Identifier: LGPL-3.0-or-later

// The parameter sets of a keyframe, which come from an encoder this project did not
// write: any bytes give a finding, nothing behind the picture changes it, and any
// SPS that bitstream_vui accepts and patches always passes whatReordering() == SaysNone.
#include "core/screen/bitstream_vui.h"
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

        // Exercise Annex B and length-prefixed normalization on arbitrary bytes.
        std::vector<uint8_t> normalized;
        for (const BitstreamFormat fmt :
             {BitstreamFormat::AnnexB, BitstreamFormat::LengthPrefixed1,
              BitstreamFormat::LengthPrefixed2, BitstreamFormat::LengthPrefixed4}) {
            NormalizeOptions opts;
            opts.codec = codec.codec;
            opts.inputFormat = fmt;
            (void)normalizeAccessUnit(input, opts, normalized);
        }
    }

    // If patchH264SpsLowLatency succeeds on a raw NAL, it must re-parse as BT.709 limited
    // range and pass whatReordering() == SaysNone.
    if (const auto patchedH264 = patchH264SpsLowLatency(input)) {
        H264SpsInfo info{};
        require(inspectH264Sps(*patchedH264, info));
        require(info.vuiPresent && info.videoSignalTypePresent && !info.videoFullRange);
        require(info.colourDescriptionPresent && info.colourPrimaries == VUI_COLOUR_BT709 &&
                info.transferCharacteristics == VUI_COLOUR_BT709 &&
                info.matrixCoefficients == VUI_COLOUR_BT709);
        require(info.bitstreamRestrictionPresent && info.maxNumReorderFrames == 0U &&
                info.maxDecFrameBuffering <= info.maxRefFrames);
        std::vector<uint8_t> au;
        appendAnnexBNal(*patchedH264, au);
        au.insert(au.end(), CODECS[0].picture.begin(), CODECS[0].picture.end());
        require(whatReordering(VideoCodec::H264, au) == Reordering::SaysNone);
    }

    // If patchHevcSpsLowLatency succeeds on a base-layer HEVC SPS, every sub-layer must
    // report zero reordering and pass whatReordering() == SaysNone.
    if (const auto patchedHevc = patchHevcSpsLowLatency(input)) {
        HevcSpsInfo info{};
        require(inspectHevcSps(*patchedHevc, info));
        require(info.allLayersZeroReorder && info.maxNumReorderPics == 0U);
        std::vector<uint8_t> au;
        appendAnnexBNal(*patchedHevc, au);
        au.insert(au.end(), CODECS[1].picture.begin(), CODECS[1].picture.end());
        require(whatReordering(VideoCodec::Hevc, au) == Reordering::SaysNone);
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
