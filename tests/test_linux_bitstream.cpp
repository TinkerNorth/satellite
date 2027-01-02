// SPDX-License-Identifier: LGPL-3.0-or-later

// Tests for Annex-B filler-NALU stripping, H.264/HEVC SPS no-reorder patching,
// and VA-API packed parameter-set builders, verified directly against
// core/screen/stream_headers.h::whatReordering().
#include "core/screen/stream_headers.h"
#include "platform/linux/screen/linux_bitstream.h"
#include "screen_test_support.h"
#include "test_util.h"

#include <cstdint>
#include <string>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::linuxos;
using satellite::screen::test::Bytes;
using satellite::screen::test::fromHex;

namespace {

Bytes concat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

void testH264PatchingAndFillerStripping() {
    const Bytes sc = fromHex("00000001");
    const Bytes pps = fromHex("68ce3c80");
    const Bytes filler = fromHex("0cffffffff80");
    const Bytes idr = fromHex("6588840021");

    TEST("H.264: SPS with no VUI is patched to Reordering::SaysNone and filler NALUs are stripped");
    // Real encoder SPS with no VUI restrictions (whatReordering == NotSaid).
    const Bytes noVuiSps = fromHex("2764001fac56805005b9");
    const Bytes rawNoVui = concat({sc, noVuiSps, sc, filler, sc, pps, sc, filler, sc, idr});
    EXPECT(whatReordering(VideoCodec::H264, rawNoVui) == Reordering::NotSaid);

    std::vector<uint8_t> patched;
    EXPECT(sanitizeAnnexB(VideoCodec::H264, rawNoVui, patched));
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::H264, patched))),
              std::string(reorderingName(Reordering::SaysNone)));
    // Verify filler NALU (0x0C) was stripped while PPS (0x68) and IDR (0x65) remain.
    bool sawFiller = false;
    bool sawPps = false;
    bool sawIdr = false;
    for (size_t i = 0; i + 4 < patched.size(); i++) {
        if (patched[i] == 0 && patched[i + 1] == 0 && patched[i + 2] == 0 && patched[i + 3] == 1) {
            const uint8_t type = patched[i + 4] & 0x1FU;
            if (type == 12) sawFiller = true;
            if (type == 8) sawPps = true;
            if (type == 5) sawIdr = true;
        }
    }
    EXPECT(!sawFiller);
    EXPECT(sawPps);
    EXPECT(sawIdr);

    TEST("H.264: SPS with B-frames (Allowed) is patched to Reordering::SaysNone and BT.709 VUI");
    const Bytes bframeSps = fromHex("67640020acd9405005bb0110000003001000000780f1831960");
    const Bytes rawBframe = concat({sc, bframeSps, sc, pps, sc, idr});
    EXPECT(whatReordering(VideoCodec::H264, rawBframe) == Reordering::Allowed);
    EXPECT(sanitizeAnnexB(VideoCodec::H264, rawBframe, patched));
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::H264, patched))),
              std::string(reorderingName(Reordering::SaysNone)));
    H264ParameterSets bframeSets{};
    EXPECT(extractH264SpsPps(patched, bframeSets));
    H264SpsInfo bframeInfo{};
    EXPECT(inspectH264Sps(bframeSets.sps, bframeInfo));
    EXPECT(bframeInfo.vuiPresent && bframeInfo.colourDescriptionPresent &&
           !bframeInfo.videoFullRange && bframeInfo.colourPrimaries == VUI_COLOUR_BT709 &&
           bframeInfo.transferCharacteristics == VUI_COLOUR_BT709 &&
           bframeInfo.matrixCoefficients == VUI_COLOUR_BT709);

    TEST("H.264: empty or filler-only input returns false from sanitizeAnnexB");
    EXPECT(!sanitizeAnnexB(VideoCodec::H264, {}, patched));
    EXPECT(!sanitizeAnnexB(VideoCodec::H264, concat({sc, filler}), patched));

    TEST("H.264: SPS already saying SaysNone stays SaysNone and keeps its capacity on reuse");
    const Bytes lowLatSps = fromHex("67640020acb200a00b760220000003002000000f11e30649");
    const Bytes rawLowLat = concat({sc, lowLatSps, sc, pps, sc, idr});
    patched.reserve(4096);
    const size_t capBefore = patched.capacity();
    EXPECT(sanitizeAnnexB(VideoCodec::H264, rawLowLat, patched));
    EXPECT_EQ(patched.capacity(), capBefore);
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::H264, patched))),
              std::string(reorderingName(Reordering::SaysNone)));
}

void testHevcPatchingAndFillerStripping() {
    const Bytes sc = fromHex("00000001");
    const Bytes hevcFiller = fromHex("4c01ffff80"); // NAL type 38 (FD_NUT): (38 << 1) = 0x4C
    const Bytes idr = fromHex("2601af0921");

    TEST(
        "HEVC: SPS with B-frames (Allowed) is patched to Reordering::SaysNone and FD_NUT stripped");
    const Bytes bframeHevcSps = fromHex(
        "420101016000000300900000030000030078a00280802d165959a4932bc05a020000030002000003007810");
    const Bytes raw = concat({sc, bframeHevcSps, sc, hevcFiller, sc, idr});
    EXPECT(whatReordering(VideoCodec::Hevc, raw) == Reordering::Allowed);

    std::vector<uint8_t> patched;
    EXPECT(sanitizeAnnexB(VideoCodec::Hevc, raw, patched));
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::Hevc, patched))),
              std::string(reorderingName(Reordering::SaysNone)));

    bool sawFiller = false;
    bool sawIdr = false;
    for (size_t i = 0; i + 5 < patched.size(); i++) {
        if (patched[i] == 0 && patched[i + 1] == 0 && patched[i + 2] == 0 && patched[i + 3] == 1) {
            const auto type = static_cast<uint8_t>((uint32_t{patched[i + 4]} >> 1U) & 0x3FU);
            if (type == 38) sawFiller = true;
            if (type == 19) sawIdr = true;
        }
    }
    EXPECT(!sawFiller);
    EXPECT(sawIdr);
}

void testPackedVaapiHeaders() {
    TEST("VA-API packed H.264 SPS/PPS always verify as Reordering::SaysNone");
    for (const uint32_t profile : {66U, 77U, 100U}) {
        PackedHeaderParams p;
        p.width = 1920;
        p.height = 1080;
        p.fps = 60;
        p.profileIdc = profile;
        p.levelIdc = 42;
        p.maxRefFrames = 1;
        const Bytes sps = buildH264SpsNal(p);
        const Bytes pps = buildH264PpsNal(p);
        const Bytes au = concat({sps, pps, fromHex("000000016588840021")});
        EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::H264, au))),
                  std::string(reorderingName(Reordering::SaysNone)));
    }

    TEST("VA-API packed HEVC VPS/SPS/PPS always verify as Reordering::SaysNone");
    PackedHeaderParams p;
    p.width = 2560;
    p.height = 1440;
    p.fps = 120;
    p.levelIdc = 150;
    p.maxRefFrames = 1;
    const Bytes vps = buildHevcVpsNal(p);
    const Bytes sps = buildHevcSpsNal(p);
    const Bytes pps = buildHevcPpsNal(p);
    const Bytes au = concat({vps, sps, pps, fromHex("000000012601af0921")});
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::Hevc, au))),
              std::string(reorderingName(Reordering::SaysNone)));

    TEST("VA-API packed HEVC Main10 HDR10 VPS/SPS/PPS declare 10-bit BT.2020 PQ and SaysNone");
    PackedHeaderParams hdrParams = p;
    hdrParams.hdr10 = true;
    const Bytes hdrVps = buildHevcVpsNal(hdrParams);
    const Bytes hdrSps = buildHevcSpsNal(hdrParams);
    const Bytes hdrPps = buildHevcPpsNal(hdrParams);
    const Bytes hdrAu = concat({hdrVps, hdrSps, hdrPps, fromHex("000000012601af0921")});
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::Hevc, hdrAu))),
              std::string(reorderingName(Reordering::SaysNone)));

    std::vector<uint8_t> sanitizedHdr;
    Hdr10MasteringMetadata meta{};
    EXPECT(sanitizeAnnexB(VideoCodec::Hevc, hdrAu, sanitizedHdr, ColorProfile::Hdr10PqBt2020Limited,
                          meta));
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::Hevc, sanitizedHdr))),
              std::string(reorderingName(Reordering::SaysNone)));
    bool sawMain10Sps = false;
    bool sawPrefixSei = false;
    for (const NalSlice& slice : splitAnnexBNals(sanitizedHdr)) {
        const std::span<const uint8_t> nal(sanitizedHdr.data() + slice.payloadOffset,
                                           slice.payloadSize);
        if (nal.size() < 2U) continue;
        const auto nalType = static_cast<uint8_t>((uint32_t{nal[0]} >> 1U) & 0x3FU);
        if (nalType == HEVC_NAL_SPS) {
            HevcSpsInfo info{};
            if (inspectHevcSps(nal, info)) {
                sawMain10Sps = (info.generalProfileIdc == 2U && info.bitDepthLuma == 10U &&
                                info.colourPrimaries == VUI_COLOUR_BT2020_PRIMARIES &&
                                info.transferCharacteristics == VUI_TRANSFER_PQ_ST2084 &&
                                info.matrixCoefficients == VUI_MATRIX_BT2020_NCL);
            }
        } else if (nalType == HEVC_NAL_PREFIX_SEI) {
            sawPrefixSei = true;
        }
    }
    EXPECT(sawMain10Sps);
    EXPECT(sawPrefixSei);
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_bitstream", [] {
        testH264PatchingAndFillerStripping();
        testHevcPatchingAndFillerStripping();
        testPackedVaapiHeaders();
    });
}
