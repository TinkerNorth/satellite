// SPDX-License-Identifier: LGPL-3.0-or-later
// Annex B / AVCC / HVCC normalizer, AUD/filler stripping, H.264 VUI/BT.709/reorder
// patching, and HEVC reorder inspection/patching against whatReordering().
#include "core/bits.h"
#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_headers.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

using namespace satellite::screen;

namespace {

using Bytes = std::vector<uint8_t>;

class BitPacker {
  public:
    BitPacker& u(uint32_t bits, uint64_t value) {
        for (uint32_t i = bits; i > 0; --i) bits_.push_back(((value >> (i - 1U)) & 1ULL) != 0ULL);
        return *this;
    }
    BitPacker& ue(uint32_t value) {
        const uint64_t coded = uint64_t{value} + 1ULL;
        uint32_t length = 0U;
        while ((coded >> (length + 1U)) != 0ULL) ++length;
        return u(length, 0U).u(length + 1U, coded);
    }
    BitPacker& se(int32_t value) {
        return ue(value > 0 ? static_cast<uint32_t>(value) * 2U - 1U
                            : static_cast<uint32_t>(-value) * 2U);
    }
    Bytes rbsp() const {
        std::vector<bool> all = bits_;
        all.push_back(true);
        while (all.size() % 8U != 0U) all.push_back(false);
        Bytes out;
        out.reserve(all.size() / 8U);
        for (size_t i = 0U; i < all.size(); i += 8U) {
            uint32_t byte = 0U;
            for (size_t bit = 0U; bit < 8U; ++bit) {
                byte = (byte << 1U) | (all[i + bit] ? 1U : 0U);
            }
            out.push_back(satellite::bits::lowByte(byte));
        }
        return out;
    }

  private:
    std::vector<bool> bits_;
};

Bytes buildH264Sps(uint8_t profile, uint32_t refFrames, uint32_t orderType, bool hasVui,
                   bool hasSignalType, bool fullRange, uint8_t primaries, bool hasRestrictions,
                   uint32_t reorder, uint32_t buffered, bool withHrd = false,
                   bool withScaling = false, bool interlaced = false, bool cropped = false) {
    BitPacker b;
    b.u(8, profile).u(8, 0).u(8, 41).ue(0);
    if (profile >= 100U) {
        const uint32_t chroma = profile == 244U ? 3U : 1U;
        b.ue(chroma);
        if (chroma == 3U) b.u(1, 0);
        b.ue(0).ue(0).u(1, 0).u(1, withScaling ? 1U : 0U);
        for (uint32_t list = 0U; withScaling && list < (chroma == 3U ? 12U : 8U); ++list) {
            const bool present = (list % 2U) == 0U;
            b.u(1, present ? 1U : 0U);
            if (!present) continue;
            if (list == 0U) {
                b.se(-8);
                continue;
            }
            for (uint32_t i = 0U; i < (list < 6U ? 16U : 64U); ++i) b.se(i % 2U == 0U ? 2 : -2);
        }
    }
    b.ue(4).ue(orderType);
    if (orderType == 0U) b.ue(4);
    if (orderType == 1U) b.u(1, 0).se(-1).se(1).ue(2).se(2).se(-2);
    b.ue(refFrames).u(1, 0).ue(119).ue(67).u(1, interlaced ? 0U : 1U);
    if (interlaced) b.u(1, 0);
    b.u(1, 1).u(1, cropped ? 1U : 0U);
    if (cropped) b.ue(0).ue(0).ue(0).ue(profile == 244U ? 8U : 4U);
    b.u(1, hasVui ? 1U : 0U);
    if (hasVui) {
        b.u(1, 1).u(8, 255).u(16, 1).u(16, 1); // aspect ratio extended SAR
        b.u(1, 1).u(1, 0);                     // overscan
        b.u(1, hasSignalType ? 1U : 0U);
        if (hasSignalType) {
            b.u(3, 2) // NTSC video_format to verify preservation
                .u(1, fullRange ? 1U : 0U)
                .u(1, 1)
                .u(8, primaries)
                .u(8, primaries)
                .u(8, primaries);
        }
        b.u(1, 1).ue(0).ue(0);                 // chroma_loc
        b.u(1, 1).u(32, 1).u(32, 120).u(1, 1); // timing_info (contains zero runs)
        b.u(1, withHrd ? 1U : 0U);
        if (withHrd) {
            b.ue(0).u(4, 1).u(4, 1).ue(1000).ue(2000).u(1, 0).u(5, 23).u(5, 23).u(5, 23).u(5, 24);
        }
        b.u(1, 0); // vcl_hrd
        if (withHrd) b.u(1, 0);
        b.u(1, 0); // pic_struct
        b.u(1, hasRestrictions ? 1U : 0U);
        if (hasRestrictions) b.u(1, 1).ue(0).ue(0).ue(12).ue(12).ue(reorder).ue(buffered);
    }
    const Bytes escaped = rbspToNal(b.rbsp());
    Bytes nal;
    nal.push_back(0x67U);
    nal.insert(nal.end(), escaped.begin(), escaped.end());
    return nal;
}

Bytes buildHevcSps(uint32_t subLayers, bool layerDetails, bool eachLayer,
                   const std::vector<uint32_t>& reorders, uint32_t dpbMinus1 = 4U,
                   uint32_t nuhLayer = 0U) {
    BitPacker b;
    b.u(4, 0).u(3, subLayers - 1U).u(1, 1);
    b.u(8, 1).u(32, 0x60000000U).u(48, 0x900000000000ULL).u(8, 120);
    for (uint32_t i = 0U; i + 1U < subLayers; ++i) b.u(2, layerDetails ? 3U : 0U);
    for (uint32_t i = subLayers - 1U; subLayers > 1U && i < 8U; ++i) b.u(2, 0U);
    for (uint32_t i = 0U; layerDetails && i + 1U < subLayers; ++i) { b.u(48, 1).u(40, 0).u(8, 90); }
    b.ue(0).ue(1).ue(1920).ue(1088).u(1, 1).ue(0).ue(0).ue(0).ue(4);
    b.ue(0).ue(0).ue(4).u(1, eachLayer ? 1U : 0U);
    for (const uint32_t r : reorders) b.ue(dpbMinus1).ue(r).ue(2);
    b.ue(0).ue(3).ue(0).ue(3).ue(0).ue(0); // trailing SPS syntax elements
    const Bytes escaped = rbspToNal(b.rbsp());
    Bytes nal;
    nal.push_back(satellite::bits::lowByte((satellite::bits::u32(HEVC_NAL_SPS) << 1U) |
                                           ((nuhLayer >> 5U) & 1U)));
    nal.push_back(static_cast<uint8_t>(((nuhLayer & 0x1FU) << 3U) | 1U));
    nal.insert(nal.end(), escaped.begin(), escaped.end());
    return nal;
}

Bytes makeLengthPrefixed(const std::vector<Bytes>& nals, size_t lengthBytes) {
    Bytes out;
    for (const Bytes& nal : nals) {
        const auto len = static_cast<uint32_t>(nal.size());
        for (size_t i = lengthBytes; i > 0U; --i) {
            out.push_back(static_cast<uint8_t>((len >> ((i - 1U) * 8U)) & 0xFFU));
        }
        out.insert(out.end(), nal.begin(), nal.end());
    }
    return out;
}

void testEmulationAndSplitting() {
    TEST("RBSP emulation-prevention round-trips all start-code prefixes");
    const Bytes raw = {0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02,
                       0x00, 0x00, 0x03, 0x00, 0x00, 0x04, 0xAB};
    const Bytes escaped = rbspToNal(raw);
    for (size_t i = 0; i + 2 < escaped.size(); ++i) {
        EXPECT(escaped[i] != 0x00 || escaped[i + 1] != 0x00 || escaped[i + 2] > 0x02);
    }
    EXPECT(nalToRbsp(escaped) == raw);

    TEST("splitAnnexBNals handles mixed 3-byte and 4-byte start codes without trailing zero leak");
    const Bytes stream = {0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x00, 0x00,
                          0x01, 0x68, 0xCE, 0x00, 0x00, 0x01, 0x65, 0x88};
    const auto slices = splitAnnexBNals(stream);
    EXPECT_EQ(slices.size(), size_t{3});
    if (slices.size() == 3U) {
        EXPECT_EQ(slices[0].payloadSize, size_t{2});
        EXPECT_EQ(slices[1].payloadSize, size_t{2});
        EXPECT_EQ(slices[2].payloadSize, size_t{2});
    }

    TEST("splitLengthPrefixedNals parses 1-, 2-, and 4-byte lengths and rejects truncation");
    const std::vector<Bytes> nals = {{0x67, 0x42, 0x00, 0x29}, {0x68, 0xCE}, {0x65, 0x88, 0x84}};
    for (const size_t lenBytes : {size_t{1}, size_t{2}, size_t{4}}) {
        const Bytes avcc = makeLengthPrefixed(nals, lenBytes);
        std::vector<NalSlice> out;
        EXPECT(splitLengthPrefixedNals(avcc, lenBytes, out));
        EXPECT_EQ(out.size(), size_t{3});
        const Bytes truncated(avcc.begin(), avcc.end() - 1);
        EXPECT(!splitLengthPrefixedNals(truncated, lenBytes, out));
        EXPECT(out.empty());
    }
    std::vector<NalSlice> invalid;
    EXPECT(!splitLengthPrefixedNals(Bytes{0x01, 0x65}, 3U, invalid));
}

void testH264PatchingAndBt709() {
    TEST("H.264 SPS without VUI gets BT.709 limited-range VUI and passes whatReordering");
    for (const uint8_t profile : {uint8_t{66}, uint8_t{77}, uint8_t{100}, uint8_t{244}}) {
        for (const uint32_t orderType : {0U, 1U, 2U}) {
            for (const uint32_t refs : {0U, 1U, 4U}) {
                const Bytes sps = buildH264Sps(profile, refs, orderType, false, false, false, 0,
                                               false, 0, 0, false, profile >= 100U, false, true);
                Bytes rawUnit;
                appendAnnexBNal(sps, rawUnit);
                appendAnnexBNal(Bytes{0x65, 0x88, 0x84}, rawUnit);
                EXPECT(whatReordering(VideoCodec::H264, rawUnit) == Reordering::NotSaid);

                const auto patched = patchH264SpsLowLatency(sps);
                EXPECT(patched.has_value());
                if (!patched) continue;

                H264SpsInfo info{};
                EXPECT(inspectH264Sps(*patched, info));
                EXPECT_EQ(info.profileIdc, profile);
                EXPECT_EQ(info.maxRefFrames, refs);
                EXPECT_EQ(info.width, 1920U);
                EXPECT_EQ(info.height, 1080U);
                EXPECT(info.vuiPresent);
                EXPECT(info.videoSignalTypePresent);
                EXPECT(!info.videoFullRange);
                EXPECT(info.colourDescriptionPresent);
                EXPECT_EQ(info.colourPrimaries, VUI_COLOUR_BT709);
                EXPECT_EQ(info.transferCharacteristics, VUI_COLOUR_BT709);
                EXPECT_EQ(info.matrixCoefficients, VUI_COLOUR_BT709);
                EXPECT(info.bitstreamRestrictionPresent);
                EXPECT_EQ(info.maxNumReorderFrames, 0U);
                EXPECT_EQ(info.maxDecFrameBuffering, info.maxRefFrames);

                Bytes patchedUnit;
                appendAnnexBNal(*patched, patchedUnit);
                appendAnnexBNal(Bytes{0x65, 0x88, 0x84}, patchedUnit);
                EXPECT(whatReordering(VideoCodec::H264, patchedUnit) == Reordering::SaysNone);
            }
        }
    }

    TEST(
        "H.264 SPS with existing VUI, HRD, full-range BT.601, and reordering is rewritten cleanly");
    const Bytes dirty =
        buildH264Sps(100, 2, 0, true, true, true, 6, true, 2, 6, true, true, false, true);
    Bytes dirtyUnit;
    appendAnnexBNal(dirty, dirtyUnit);
    appendAnnexBNal(Bytes{0x65, 0x88, 0x84}, dirtyUnit);
    EXPECT(whatReordering(VideoCodec::H264, dirtyUnit) == Reordering::Allowed);

    const auto cleaned = patchH264SpsLowLatency(dirty);
    EXPECT(cleaned.has_value());
    if (!cleaned) return;
    H264SpsInfo info{};
    EXPECT(inspectH264Sps(*cleaned, info));
    EXPECT_EQ(info.videoFormat, uint8_t{2}); // preserved from existing VUI
    EXPECT(!info.videoFullRange);
    EXPECT_EQ(info.colourPrimaries, VUI_COLOUR_BT709);
    EXPECT_EQ(info.transferCharacteristics, VUI_COLOUR_BT709);
    EXPECT_EQ(info.matrixCoefficients, VUI_COLOUR_BT709);
    EXPECT_EQ(info.maxNumReorderFrames, 0U);
    EXPECT_EQ(info.maxDecFrameBuffering, 2U);

    Bytes cleanedUnit;
    appendAnnexBNal(*cleaned, cleanedUnit);
    appendAnnexBNal(Bytes{0x65, 0x88, 0x84}, cleanedUnit);
    EXPECT(whatReordering(VideoCodec::H264, cleanedUnit) == Reordering::SaysNone);
}

void testHevcInspectionAndPatching() {
    TEST("HEVC SPS multi-sub-layer reordering is inspected and patched to SaysNone");
    for (const bool details : {false, true}) {
        const Bytes sps = buildHevcSps(3, details, true, {0, 2, 1}, 4);
        HevcSpsInfo before{};
        EXPECT(inspectHevcSps(sps, before));
        EXPECT_EQ(before.width, 1920U);
        EXPECT_EQ(before.height, 1080U);
        EXPECT(!before.allLayersZeroReorder);

        Bytes rawUnit;
        appendAnnexBNal(sps, rawUnit);
        appendAnnexBNal(Bytes{0x26, 0x01, 0xAF}, rawUnit);
        EXPECT(whatReordering(VideoCodec::Hevc, rawUnit) == Reordering::Allowed);

        const auto patched = patchHevcSpsLowLatency(sps);
        EXPECT(patched.has_value());
        if (!patched) continue;

        HevcSpsInfo after{};
        EXPECT(inspectHevcSps(*patched, after));
        EXPECT(after.allLayersZeroReorder);
        EXPECT_EQ(after.maxNumReorderPics, 0U);
        EXPECT_EQ(after.maxDecPicBufferingMinus1, 4U);
        EXPECT_EQ(after.width, 1920U);
        EXPECT_EQ(after.height, 1080U);

        Bytes patchedUnit;
        appendAnnexBNal(*patched, patchedUnit);
        appendAnnexBNal(Bytes{0x26, 0x01, 0xAF}, patchedUnit);
        EXPECT(whatReordering(VideoCodec::Hevc, patchedUnit) == Reordering::SaysNone);
    }

    TEST("HEVC non-base-layer and zero-temporal-id SPS are rejected by base-layer helpers");
    const Bytes enhSps = buildHevcSps(1, false, true, {1}, 2, 3);
    HevcSpsInfo info{};
    EXPECT(!inspectHevcSps(enhSps, info));
    EXPECT(!patchHevcSpsLowLatency(enhSps).has_value());
    Bytes badTidSps = buildHevcSps(1, false, true, {0}, 2, 0);
    badTidSps[1] = static_cast<uint8_t>(badTidSps[1] & 0xF8U); // temporal_id_plus1 = 0 (invalid)
    EXPECT(!inspectHevcSps(badTidSps, info));
    EXPECT(!patchHevcSpsLowLatency(badTidSps).has_value());
}

void testNormalizeAndStripAudFiller() {
    TEST("normalizeAccessUnit converts AVCC to Annex B, prepends & patches SPS, strips AUD/filler");
    const Bytes sps = buildH264Sps(100, 2, 2, false, false, false, 0, false, 0, 0);
    const Bytes pps = {0x68, 0xCE, 0x3C, 0x80};
    const Bytes aud = {0x09, 0x10};
    const Bytes filler(512, 0xFF);
    Bytes fillerNal;
    fillerNal.push_back(0x0CU);
    fillerNal.insert(fillerNal.end(), filler.begin(), filler.end());
    const Bytes idr = {0x65, 0x88, 0x84, 0x00, 0x21};

    const Bytes avcc = makeLengthPrefixed({aud, fillerNal, idr}, 4U);
    const std::array<std::span<const uint8_t>, 2> prepend = {sps, pps};
    NormalizeOptions opts;
    opts.codec = VideoCodec::H264;
    opts.inputFormat = BitstreamFormat::LengthPrefixed4;
    opts.stripAudAndFiller = true;
    opts.patchSps = true;
    opts.prependNals = prepend;

    Bytes out;
    EXPECT(normalizeAccessUnit(avcc, opts, out));
    EXPECT(whatReordering(VideoCodec::H264, out) == Reordering::SaysNone);
    const auto slices = splitAnnexBNals(out);
    EXPECT_EQ(slices.size(), size_t{3}); // SPS, PPS, IDR (AUD and 513B filler stripped)
    EXPECT(out.size() < 200U);
    H264ParameterSets ps{};
    EXPECT(extractH264SpsPps(out, ps));
    EXPECT(ps.pps == pps);

    TEST("normalizeAccessUnit strips HEVC AUD (35) and filler (38) and patches HVCC keyframes");
    const Bytes vps = {0x40, 0x01, 0x0C, 0x01};
    const Bytes hevcSps = buildHevcSps(1, false, true, {2}, 3);
    const Bytes hevcPps = {0x44, 0x01, 0xC1, 0x72};
    const Bytes hevcAud = {static_cast<uint8_t>(HEVC_NAL_AUD << 1U), 0x01, 0x50};
    Bytes hevcFiller = {static_cast<uint8_t>(HEVC_NAL_FILLER << 1U), 0x01};
    hevcFiller.insert(hevcFiller.end(), 300U, 0xFFU);
    const Bytes hevcIdr = {0x26, 0x01, 0xAF, 0x09};

    const Bytes hvcc = makeLengthPrefixed({hevcAud, hevcFiller, hevcIdr}, 4U);
    const std::array<std::span<const uint8_t>, 3> hevcPrepend = {vps, hevcSps, hevcPps};
    opts.codec = VideoCodec::Hevc;
    opts.prependNals = hevcPrepend;
    EXPECT(normalizeAccessUnit(hvcc, opts, out));
    EXPECT(whatReordering(VideoCodec::Hevc, out) == Reordering::SaysNone);
    EXPECT_EQ(splitAnnexBNals(out).size(), size_t{4}); // VPS, SPS, PPS, IDR
    HevcParameterSets hps{};
    EXPECT(extractHevcVpsSpsPps(out, hps));
    EXPECT(hps.vps == vps);
    EXPECT(hps.pps == hevcPps);
}

void testHdr10HevcAndAv1Builders() {
    TEST("HEVC SPS with HDR10 profile gets BT.2020 PQ VUI + zero reorder + SEI 137/144");
    // Build a complete minimal HEVC SPS (including scaling/amp/sao/pcm/rps/lt/tmvp/strong/vui=0)
    BitPacker b;
    b.u(4, 0).u(3, 0).u(1, 1); // vps_id, max_sub_layers_minus1=0, temporal_id_nesting=1
    b.u(8, 2).u(32, 0x20000000U).u(48, 0x900000000000ULL).u(8, 150); // Main10
    b.ue(0).ue(1).ue(3840).ue(2160).u(1, 0);                         // sps_id, 4:2:0, 4K, no crop
    b.ue(2).ue(2).ue(4);                                             // 10-bit luma/chroma, poc
    b.u(1, 1).ue(4).ue(2).ue(1);                                     // reorder=2 (dirty)
    b.ue(0).ue(3).ue(0).ue(3).ue(0).ue(0);                           // cb/tb sizes & depth
    b.u(1, 0).u(1, 1).u(1, 1).u(1, 0); // scaling=0, amp=1, sao=1, pcm=0
    b.ue(0).u(1, 0).u(1, 1).u(1, 1);   // st_rps=0, lt=0, tmvp=1, strong=1
    b.u(1, 0).u(1, 0);                 // vui_present=0, ext=0
    const Bytes escaped = rbspToNal(b.rbsp());
    Bytes hdrSps;
    hdrSps.push_back(satellite::bits::lowByte(satellite::bits::u32(HEVC_NAL_SPS) << 1U));
    hdrSps.push_back(0x01U);
    hdrSps.insert(hdrSps.end(), escaped.begin(), escaped.end());

    const auto patched = patchHevcSpsLowLatency(hdrSps, ColorProfile::Hdr10PqBt2020Limited);
    EXPECT(patched.has_value());
    if (patched) {
        HevcSpsInfo info{};
        EXPECT(inspectHevcSps(*patched, info));
        EXPECT_EQ(info.bitDepthLuma, 10U);
        EXPECT(info.allLayersZeroReorder);
        EXPECT(info.vuiPresent);
        EXPECT(info.videoSignalTypePresent);
        EXPECT(!info.videoFullRange);
        EXPECT(info.colourDescriptionPresent);
        EXPECT_EQ(info.colourPrimaries, VUI_COLOUR_BT2020_PRIMARIES);
        EXPECT_EQ(info.transferCharacteristics, VUI_TRANSFER_PQ_ST2084);
        EXPECT_EQ(info.matrixCoefficients, VUI_MATRIX_BT2020_NCL);
    }

    const Hdr10MasteringMetadata meta;
    const Bytes sei = buildHevcHdr10SeiNal(meta);
    EXPECT(sei.size() > 30U);
    EXPECT_EQ(static_cast<uint8_t>((satellite::bits::u32(sei[0]) >> 1U) & 0x3FU),
              HEVC_NAL_PREFIX_SEI);
    const Bytes seiRbsp = nalToRbsp(std::span<const uint8_t>(sei).subspan(2));
    EXPECT_EQ(seiRbsp[0], HEVC_SEI_MASTERING_DISPLAY);
    EXPECT_EQ(seiRbsp[1], uint8_t{24});
    EXPECT_EQ(seiRbsp[26], HEVC_SEI_CONTENT_LIGHT_LEVEL);
    EXPECT_EQ(seiRbsp[27], uint8_t{4});

    TEST("normalizeAccessUnit injects HDR10 SEI right after HEVC SPS when requested");
    NormalizeOptions opts;
    opts.codec = VideoCodec::Hevc;
    opts.inputFormat = BitstreamFormat::AnnexB;
    opts.patchSps = true;
    opts.colorProfile = ColorProfile::Hdr10PqBt2020Limited;
    opts.hdr10Metadata = meta;
    Bytes inAu;
    appendAnnexBNal(hdrSps, inAu);
    appendAnnexBNal(Bytes{0x26, 0x01, 0xAF}, inAu);
    Bytes outAu;
    EXPECT(normalizeAccessUnit(inAu, opts, outAu));
    const auto outNals = splitAnnexBNals(outAu);
    EXPECT_EQ(outNals.size(), size_t{3}); // SPS, PREFIX_SEI, IDR
    if (outNals.size() == 3U) {
        const auto secondType = static_cast<uint8_t>(
            (satellite::bits::u32(outAu[outNals[1].payloadOffset]) >> 1U) & 0x3FU);
        EXPECT_EQ(secondType, HEVC_NAL_PREFIX_SEI);
    }

    TEST("normalizeAccessUnit emits HDR10 SEI at most once even with repeated HEVC SPS");
    Bytes dupAu;
    appendAnnexBNal(hdrSps, dupAu);
    appendAnnexBNal(hdrSps, dupAu);
    appendAnnexBNal(Bytes{0x26, 0x01, 0xAF}, dupAu);
    Bytes dupOut;
    EXPECT(normalizeAccessUnit(dupAu, opts, dupOut));
    size_t seiCount = 0U;
    for (const NalSlice& sl : splitAnnexBNals(dupOut)) {
        const auto t =
            static_cast<uint8_t>((satellite::bits::u32(dupOut[sl.payloadOffset]) >> 1U) & 0x3FU);
        if (t == HEVC_NAL_PREFIX_SEI) ++seiCount;
    }
    EXPECT_EQ(seiCount, size_t{1});

    TEST("AV1 color_config and HDR10 MDCV/CLL metadata OBUs match ITU-T H.273 / AV1 6.7");
    const Av1ColorConfig sdr = av1ColorConfigFor(ColorProfile::SdrBt709Limited);
    EXPECT_EQ(sdr.bitDepth, uint8_t{8});
    EXPECT_EQ(sdr.colorPrimaries, VUI_COLOUR_BT709);
    const Av1ColorConfig hdr = av1ColorConfigFor(ColorProfile::Hdr10PqBt2020Limited);
    EXPECT_EQ(hdr.bitDepth, uint8_t{10});
    EXPECT_EQ(hdr.colorPrimaries, VUI_COLOUR_BT2020_PRIMARIES);
    EXPECT_EQ(hdr.transferCharacteristics, VUI_TRANSFER_PQ_ST2084);
    EXPECT_EQ(hdr.matrixCoefficients, VUI_MATRIX_BT2020_NCL);
    EXPECT(!hdr.colorRangeFull);

    const Bytes obus = buildAv1Hdr10MetadataObus(meta);
    // OBU 1: header(1) + size(1, value 26) + type(1, MDCV=2) + 24 bytes + trailing(1) = 28 bytes
    // OBU 2: header(1) + size(1, value 6) + type(1, CLL=1) + 4 bytes + trailing(1) = 8 bytes
    EXPECT_EQ(obus.size(), size_t{36});
    EXPECT_EQ(static_cast<uint8_t>((satellite::bits::u32(obus[0]) >> 3U) & 0x0FU),
              AV1_OBU_METADATA);
    EXPECT_EQ(obus[2], AV1_METADATA_TYPE_HDR_MDCV);
    EXPECT_EQ(static_cast<uint8_t>((satellite::bits::u32(obus[28]) >> 3U) & 0x0FU),
              AV1_OBU_METADATA);
    EXPECT_EQ(obus[30], AV1_METADATA_TYPE_HDR_CLL);
}

} // namespace

int main() {
    return satellite::test::runMain("test_bitstream_vui", [] {
        testEmulationAndSplitting();
        testH264PatchingAndBt709();
        testHevcInspectionAndPatching();
        testNormalizeAndStripAudFiller();
        testHdr10HevcAndAv1Builders();
    });
}
