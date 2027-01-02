// SPDX-License-Identifier: LGPL-3.0-or-later
// AVCC/HVCC to Annex B conversion, filler stripping, and SPS low-latency VUI
// patching against real VideoToolbox output and synthetic edge cases.
#include "adapters/screen/mac_bitstream.h"
#include "core/bits.h"
#include "core/screen/stream_headers.h"
#include "screen_test_support.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

using namespace satellite::screen;
using satellite::screen::test::Bytes;
using satellite::screen::test::fromHex;

namespace {

Bytes makeLengthPrefixed(const std::vector<Bytes>& nals, uint32_t lengthSize) {
    Bytes out;
    for (const Bytes& nal : nals) {
        const auto len = static_cast<uint32_t>(nal.size());
        for (uint32_t i = 0U; i < lengthSize; ++i) {
            const uint32_t shift = (lengthSize - 1U - i) * 8U;
            out.push_back(satellite::bits::lowByte(len >> shift));
        }
        out.insert(out.end(), nal.begin(), nal.end());
    }
    return out;
}

void testEmulationPreventionRoundTrip() {
    TEST("annexBToRbsp and rbspToAnnexB round-trip zero runs and preserve payload");
    const Bytes rbsp = {0x00U, 0x00U, 0x00U, 0x01U, 0x00U, 0x00U, 0x02U, 0x00U,
                        0x00U, 0x03U, 0x00U, 0x00U, 0x04U, 0x55U, 0xAAU};
    const Bytes escaped = rbspToAnnexB(rbsp);
    EXPECT(escaped.size() > rbsp.size());
    for (size_t i = 0U; i + 2U < escaped.size(); ++i) {
        const bool forbiddenStart =
            escaped[i] == 0x00U && escaped[i + 1U] == 0x00U && escaped[i + 2U] <= 0x02U;
        EXPECT(!forbiddenStart);
    }
    const Bytes decoded = annexBToRbsp(escaped);
    EXPECT(decoded == rbsp);
}

void testH264SpsPatchingRealMacEncoders() {
    TEST("H.264 SPS without VUI (macOS 15 HW VideoToolbox) patches to SaysNone");
    const Bytes mac15HwSps = fromHex("2764001fac56805005b9");
    H264SpsInfo before{};
    EXPECT(inspectH264Sps(mac15HwSps, before));
    EXPECT(!before.vuiPresent);
    EXPECT(!before.bitstreamRestrictionPresent);

    const std::optional<Bytes> patched15 = patchH264SpsLowLatency(mac15HwSps);
    EXPECT(patched15.has_value());
    if (!patched15) return;

    H264SpsInfo after{};
    EXPECT(inspectH264Sps(*patched15, after));
    EXPECT(after.vuiPresent);
    EXPECT(after.bitstreamRestrictionPresent);
    EXPECT_EQ(after.maxNumReorderFrames, 0U);
    EXPECT_EQ(after.maxDecFrameBuffering, after.maxRefFrames);

    Bytes au = fromHex("00000001");
    au.insert(au.end(), patched15->begin(), patched15->end());
    const Bytes ppsAndIdr = fromHex("0000000128ee3cb0000000016588840021");
    au.insert(au.end(), ppsAndIdr.begin(), ppsAndIdr.end());
    EXPECT(whatReordering(VideoCodec::H264, au) == Reordering::SaysNone);
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::H264, au, true));

    TEST("H.264 SPS with VUI but no bitstream restrictions (macOS SW VideoToolbox) patches to "
         "SaysNone");
    const Bytes macSwSps = fromHex("2764001fac523014016ec05a8101011856bdef8080");
    H264SpsInfo swBefore{};
    EXPECT(inspectH264Sps(macSwSps, swBefore));
    EXPECT(swBefore.vuiPresent);
    EXPECT(!swBefore.bitstreamRestrictionPresent);

    const std::optional<Bytes> patchedSw = patchH264SpsLowLatency(macSwSps);
    EXPECT(patchedSw.has_value());
    if (!patchedSw) return;
    H264SpsInfo swAfter{};
    EXPECT(inspectH264Sps(*patchedSw, swAfter));
    EXPECT_EQ(swAfter.maxNumReorderFrames, 0U);
    EXPECT_EQ(swAfter.maxDecFrameBuffering, swAfter.maxRefFrames);

    Bytes swAu = fromHex("00000001");
    swAu.insert(swAu.end(), patchedSw->begin(), patchedSw->end());
    swAu.insert(swAu.end(), ppsAndIdr.begin(), ppsAndIdr.end());
    EXPECT(whatReordering(VideoCodec::H264, swAu) == Reordering::SaysNone);
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::H264, swAu, true));

    TEST("H.264 SPS already declaring no reordering (M1 Max HW VideoToolbox) stays SaysNone");
    const Bytes m1HwSps = fromHex("2764002aac1314501e0089f966a0202020f0804258");
    const std::optional<Bytes> patchedM1 = patchH264SpsLowLatency(m1HwSps);
    EXPECT(patchedM1.has_value());
    if (!patchedM1) return;
    H264SpsInfo m1After{};
    EXPECT(inspectH264Sps(*patchedM1, m1After));
    EXPECT_EQ(m1After.maxNumReorderFrames, 0U);
    EXPECT_EQ(m1After.maxDecFrameBuffering, m1After.maxRefFrames);

    Bytes m1Au = fromHex("00000001");
    m1Au.insert(m1Au.end(), patchedM1->begin(), patchedM1->end());
    m1Au.insert(m1Au.end(), ppsAndIdr.begin(), ppsAndIdr.end());
    EXPECT(whatReordering(VideoCodec::H264, m1Au) == Reordering::SaysNone);
}

void testHevcSpsPatching() {
    TEST("HEVC SPS with B-frame reordering patches to SaysNone");
    const Bytes hevcWithB = fromHex("420101016000000300900000030000030078a00280802d165959a4932bc05"
                                    "a020000030002000003007810");
    HevcSpsInfo before{};
    EXPECT(inspectHevcSps(hevcWithB, before));
    EXPECT(before.maxNumReorderPics > 0U);

    const std::optional<Bytes> patched = patchHevcSpsLowLatency(hevcWithB);
    EXPECT(patched.has_value());
    if (!patched) return;

    HevcSpsInfo after{};
    EXPECT(inspectHevcSps(*patched, after));
    EXPECT_EQ(after.maxNumReorderPics, 0U);

    Bytes au = fromHex("00000001");
    au.insert(au.end(), patched->begin(), patched->end());
    const Bytes idr = fromHex("000000012601af0921");
    au.insert(au.end(), idr.begin(), idr.end());
    EXPECT(whatReordering(VideoCodec::Hevc, au) == Reordering::SaysNone);
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::Hevc, au, true));
}

void testLengthPrefixedConversionAndFillerStrip() {
    TEST("AVCC to Annex B prepends patched SPS/PPS on keyframes and strips H.264 filler NALUs");
    const Bytes sps = fromHex("2764001fac56805005b9");
    const Bytes pps = fromHex("28ee3cb0");
    const Bytes filler = fromHex("0cffffffffffffffff80");
    const Bytes idr = fromHex("6588840021aa");
    const Bytes avcc = makeLengthPrefixed({filler, idr, filler}, 4U);
    const std::array<std::span<const uint8_t>, 2> params = {sps, pps};

    Bytes out;
    EXPECT(convertLengthPrefixedToAnnexB(VideoCodec::H264, avcc, 4U, params, true, out));
    EXPECT(whatReordering(VideoCodec::H264, out) == Reordering::SaysNone);
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::H264, out, true));

    const std::vector<AnnexBNalSlice> slices = splitAnnexBNals(out);
    EXPECT_EQ(slices.size(), size_t{3});
    for (const AnnexBNalSlice& s : slices) {
        const uint8_t nalType =
            satellite::bits::lowByte(satellite::bits::u32(out[s.payloadOffset]) & 0x1FU);
        EXPECT(nalType != H264_NAL_FILLER);
    }

    TEST("HVCC to Annex B strips HEVC filler NALUs (type 38) on predicted frames");
    const Bytes hevcFiller = fromHex("4c01ffffffff80"); // (0x4c >> 1) & 0x3f == 38
    const Bytes hevcSlice = fromHex("0201d0112233");    // type 1 TRAIL_R
    const Bytes hvcc = makeLengthPrefixed({hevcFiller, hevcSlice}, 2U);
    EXPECT(convertLengthPrefixedToAnnexB(VideoCodec::Hevc, hvcc, 2U, {}, false, out));
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::Hevc, out, false));
    EXPECT_EQ(splitAnnexBNals(out).size(), size_t{1});

    TEST("malformed, zero-length, or slice-less length-prefixed input is rejected");
    const Bytes truncated = {0x00U, 0x00U, 0x00U, 0x10U, 0x65U, 0x88U};
    EXPECT(!convertLengthPrefixedToAnnexB(VideoCodec::H264, truncated, 4U, params, true, out));
    EXPECT(!convertLengthPrefixedToAnnexB(VideoCodec::H264, avcc, 3U, params, true, out));
    const Bytes zeroLen = {0x00U, 0x00U, 0x00U, 0x00U};
    EXPECT(!convertLengthPrefixedToAnnexB(VideoCodec::H264, zeroLen, 4U, params, true, out));
    const Bytes fillerOnly = makeLengthPrefixed({filler}, 4U);
    EXPECT(!convertLengthPrefixedToAnnexB(VideoCodec::H264, fillerOnly, 4U, params, true, out));
    EXPECT(!isValidAnnexBAccessUnit(VideoCodec::H264, fromHex("65888400"), false));
    EXPECT(!isValidAnnexBAccessUnit(VideoCodec::H264, fromHex("0000000168ce3c80"), false));
    EXPECT(!isValidAnnexBAccessUnit(VideoCodec::H264, fromHex("0000000165888400"), true));

    TEST("HVCC HDR10 Main10 keyframe patches SPS to BT.2020 PQ limited and injects SEI 137/144");
    const Bytes hevcSps = fromHex("420101016000000300900000030000030078a00280802d165959a4932bc05"
                                  "a020000030002000003007810");
    const Bytes hevcIdr = fromHex("2601af0921");
    const Bytes hvccHdr = makeLengthPrefixed({hevcIdr}, 4U);
    const std::array<std::span<const uint8_t>, 1> hdrParams = {hevcSps};
    Hdr10MasteringMetadata meta{};
    EXPECT(convertLengthPrefixedToAnnexB(VideoCodec::Hevc, hvccHdr, 4U, hdrParams, true, out,
                                         ColorProfile::Hdr10PqBt2020Limited, meta));
    EXPECT(whatReordering(VideoCodec::Hevc, out) == Reordering::SaysNone);
    bool sawHdrSps = false;
    bool sawPrefixSei = false;
    for (const AnnexBNalSlice& s : splitAnnexBNals(out)) {
        const std::span<const uint8_t> nal(out.data() + s.payloadOffset, s.payloadSize);
        if (nal.size() < 2U) continue;
        const auto t = static_cast<uint8_t>((satellite::bits::u32(nal[0]) >> 1U) & 0x3FU);
        if (t == HEVC_NAL_SPS) {
            HevcSpsInfo info{};
            if (inspectHevcSps(nal, info)) {
                sawHdrSps = (info.colourPrimaries == VUI_COLOUR_BT2020_PRIMARIES &&
                             info.transferCharacteristics == VUI_TRANSFER_PQ_ST2084 &&
                             info.matrixCoefficients == VUI_MATRIX_BT2020_NCL &&
                             !info.videoFullRange && info.maxNumReorderPics == 0U);
            }
        } else if (t == HEVC_NAL_PREFIX_SEI) {
            sawPrefixSei = true;
        }
    }
    EXPECT(sawHdrSps);
    EXPECT(sawPrefixSei);
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_bitstream", [] {
        testEmulationPreventionRoundTrip();
        testH264SpsPatchingRealMacEncoders();
        testHevcSpsPatching();
        testLengthPrefixedConversionAndFillerStrip();
    });
}
