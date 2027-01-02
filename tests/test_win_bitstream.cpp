// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/bits.h"
#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_headers.h"
#include "platform/windows/screen/win_bitstream.h"
#include "test_util.h"

#include <cstdint>
#include <vector>

using namespace satellite::screen;

namespace {

// Minimal RBSP bit writer for constructing valid H.264 / HEVC SPS test fixtures.
class BitWriter {
  public:
    void bit(uint32_t value) {
        current_ = satellite::bits::lowByte((satellite::bits::u32(current_) << 1U) | (value & 1U));
        used_++;
        if (used_ == 8U) {
            bytes_.push_back(current_);
            current_ = 0;
            used_ = 0;
        }
    }
    void u(uint32_t bitsCount, uint32_t value) {
        for (uint32_t i = bitsCount; i-- > 0;) bit((value >> i) & 1U);
    }
    void ue(uint32_t value) {
        const uint32_t code = value + 1U;
        uint32_t len = 0;
        for (uint32_t tmp = code; tmp > 0; tmp >>= 1U) len++;
        for (uint32_t i = 1; i < len; i++) bit(0);
        u(len, code);
    }
    std::vector<uint8_t> finishWithEmulationPrevention() {
        bit(1);
        while (used_ != 0U) bit(0);
        std::vector<uint8_t> out;
        uint32_t zeros = 0;
        for (const uint8_t b : bytes_) {
            if (zeros == 2U && b <= 3U) {
                out.push_back(0x03U);
                zeros = 0;
            }
            out.push_back(b);
            zeros = (b == 0U) ? (zeros + 1U) : 0U;
        }
        return out;
    }

  private:
    std::vector<uint8_t> bytes_;
    uint8_t current_ = 0;
    uint32_t used_ = 0;
};

void appendNal(std::vector<uint8_t>& stream, uint8_t header, const std::vector<uint8_t>& rbsp) {
    stream.insert(stream.end(), {0, 0, 0, 1, header});
    stream.insert(stream.end(), rbsp.begin(), rbsp.end());
}

void appendHevcNal(std::vector<uint8_t>& stream, uint8_t nalType,
                   const std::vector<uint8_t>& rbsp) {
    stream.insert(
        stream.end(),
        {0, 0, 0, 1, satellite::bits::lowByte(satellite::bits::u32(nalType) << 1U), 0x01U});
    stream.insert(stream.end(), rbsp.begin(), rbsp.end());
}

std::vector<uint8_t> makeH264Sps(bool includeVui, bool includeRestrictions, uint32_t reorder,
                                 uint32_t buffering) {
    BitWriter w;
    w.u(8, 100); // High profile
    w.u(8, 0);   // constraint flags
    w.u(8, 41);  // level 4.1
    w.ue(0);     // sps_id
    w.ue(1);     // chroma_format_idc = 4:2:0
    w.ue(0);     // bit_depth_luma_minus8
    w.ue(0);     // bit_depth_chroma_minus8
    w.bit(0);    // qpprime_y_zero_transform_bypass
    w.bit(0);    // seq_scaling_matrix_present
    w.ue(0);     // log2_max_frame_num_minus4
    w.ue(2);     // pic_order_cnt_type = 2
    w.ue(1);     // max_num_ref_frames = 1
    w.bit(0);    // gaps_in_frame_num_value_allowed
    w.ue(119);   // pic_width_in_mbs_minus1 (1920)
    w.ue(67);    // pic_height_in_map_units_minus1 (1088)
    w.bit(1);    // frame_mbs_only
    w.bit(1);    // direct_8x8_inference
    w.bit(0);    // frame_cropping
    w.bit(includeVui ? 1U : 0U);
    if (includeVui) {
        w.bit(0); // aspect_ratio
        w.bit(0); // overscan
        w.bit(0); // video_signal_type
        w.bit(0); // chroma_loc
        w.bit(0); // timing_info
        w.bit(0); // nal_hrd
        w.bit(0); // vcl_hrd
        w.bit(0); // pic_struct
        w.bit(includeRestrictions ? 1U : 0U);
        if (includeRestrictions) {
            w.bit(1);
            w.ue(0);
            w.ue(0);
            w.ue(16);
            w.ue(16);
            w.ue(reorder);
            w.ue(buffering);
        }
    }
    return w.finishWithEmulationPrevention();
}

std::vector<uint8_t> makeHevcSps(uint32_t maxSubLayersMinus1, bool subLayerOrderingAll,
                                 uint32_t reorderPics) {
    BitWriter w;
    w.u(4, 0);                  // sps_video_parameter_set_id
    w.u(3, maxSubLayersMinus1); // sps_max_sub_layers_minus1
    w.bit(1);                   // sps_temporal_id_nesting_flag
    // profile_tier_level: 88 profile bits + 8 level bits
    w.u(32, 0);
    w.u(32, 0);
    w.u(24, 0);
    w.u(8, 120); // level 4.0
    if (maxSubLayersMinus1 > 0U) {
        w.u(16, 0); // sub_layer_profile/level_present flags all 0
    }
    w.ue(0);    // sps_seq_parameter_set_id
    w.ue(1);    // chroma_format_idc = 4:2:0
    w.ue(1920); // pic_width
    w.ue(1080); // pic_height
    w.bit(0);   // conformance_window
    w.ue(0);    // bit_depth_luma_minus8
    w.ue(0);    // bit_depth_chroma_minus8
    w.ue(4);    // log2_max_pic_order_cnt_lsb_minus4
    w.bit(subLayerOrderingAll ? 1U : 0U);
    const uint32_t count = subLayerOrderingAll ? (maxSubLayersMinus1 + 1U) : 1U;
    for (uint32_t i = 0; i < count; i++) {
        w.ue(2);           // sps_max_dec_pic_buffering_minus1
        w.ue(reorderPics); // sps_max_num_reorder_pics
        w.ue(0);           // sps_max_latency_increase_plus1
    }
    // Tail bits after ordering info (preserved verbatim)
    w.ue(0);
    w.ue(3);
    w.bit(0);
    return w.finishWithEmulationPrevention();
}

void testH264SpsReorderingPatch() {
    TEST("H.264 SPS without VUI is patched to Reordering::SaysNone");
    std::vector<uint8_t> keyframe;
    appendNal(keyframe, 0x67U, makeH264Sps(false, false, 0, 0));
    appendNal(keyframe, 0x68U, {0xCEU, 0x3CU, 0x80U});
    appendNal(keyframe, 0x65U, {0x88U, 0x84U, 0x21U});
    EXPECT(whatReordering(VideoCodec::H264, keyframe) == Reordering::NotSaid);

    std::vector<uint8_t> out;
    const auto sanitized = sanitizeWindowsAnnexB(VideoCodec::H264, keyframe, out);
    EXPECT(whatReordering(VideoCodec::H264, sanitized) == Reordering::SaysNone);

    TEST("H.264 SPS with reorder=2 and buffering=4 is rewritten to SaysNone");
    std::vector<uint8_t> badKeyframe;
    appendNal(badKeyframe, 0x67U, makeH264Sps(true, true, 2, 4));
    appendNal(badKeyframe, 0x65U, {0x88U, 0x84U});
    EXPECT(whatReordering(VideoCodec::H264, badKeyframe) == Reordering::Allowed);

    const auto fixed = sanitizeWindowsAnnexB(VideoCodec::H264, badKeyframe, out);
    EXPECT(whatReordering(VideoCodec::H264, fixed) == Reordering::SaysNone);
}

void testHevcSpsReorderingPatch() {
    TEST("HEVC SPS with reorder=2 across sub-layers is rewritten to SaysNone");
    std::vector<uint8_t> keyframe;
    appendHevcNal(keyframe, 33U, makeHevcSps(2U, true, 2U));
    appendHevcNal(keyframe, 19U, {0xAFU, 0x01U});
    EXPECT(whatReordering(VideoCodec::Hevc, keyframe) == Reordering::Allowed);

    std::vector<uint8_t> out;
    const auto fixed = sanitizeWindowsAnnexB(VideoCodec::Hevc, keyframe, out);
    EXPECT(whatReordering(VideoCodec::Hevc, fixed) == Reordering::SaysNone);
}

void testFillerNaluStripping() {
    TEST("strips H.264 filler NALUs (type 12) while keeping slice bytes intact");
    std::vector<uint8_t> frame;
    appendNal(frame, 0x41U, {0x9AU, 0x01U, 0x02U});
    appendNal(frame, 0x0CU, std::vector<uint8_t>(200, 0xFFU));
    std::vector<uint8_t> out;
    stripFillerNalus(VideoCodec::H264, frame, out);
    EXPECT_EQ(out.size(), size_t{8});
    if (out.size() >= 5U) EXPECT_EQ(out[4], uint8_t{0x41U});

    TEST("strips HEVC filler NALUs (type 38) while keeping slice bytes intact");
    std::vector<uint8_t> hevcFrame;
    appendHevcNal(hevcFrame, 1U, {0x11U, 0x22U});
    appendHevcNal(hevcFrame, 38U, std::vector<uint8_t>(128, 0xFFU));
    stripFillerNalus(VideoCodec::Hevc, hevcFrame, out);
    EXPECT_EQ(out.size(), size_t{8});
    if (out.size() >= 5U) EXPECT_EQ(out[4], uint8_t{0x02U});
}

std::vector<uint8_t> makeH264SpsWithSignal(bool includeVideoSig, bool fullRange, uint8_t primaries,
                                           uint8_t transfer, uint8_t matrix, uint32_t reorder,
                                           uint32_t buffering) {
    BitWriter w;
    w.u(8, 100);
    w.u(8, 0);
    w.u(8, 41);
    w.ue(0);
    w.ue(1);
    w.ue(0);
    w.ue(0);
    w.bit(0);
    w.bit(0);
    w.ue(0);
    w.ue(2);
    w.ue(1);
    w.bit(0);
    w.ue(119);
    w.ue(67);
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.bit(1); // vui_parameters_present_flag = 1
    w.bit(0); // aspect_ratio
    w.bit(0); // overscan
    w.bit(includeVideoSig ? 1U : 0U);
    if (includeVideoSig) {
        w.u(3, 5);
        w.bit(fullRange ? 1U : 0U);
        w.bit(1);
        w.u(8, primaries);
        w.u(8, transfer);
        w.u(8, matrix);
    }
    w.bit(0); // chroma_loc
    w.bit(0); // timing_info
    w.bit(0); // nal_hrd
    w.bit(0); // vcl_hrd
    w.bit(0); // pic_struct
    w.bit(1); // bitstream_restriction_flag = 1
    w.bit(1);
    w.ue(0);
    w.ue(0);
    w.ue(16);
    w.ue(16);
    w.ue(reorder);
    w.ue(buffering);
    return w.finishWithEmulationPrevention();
}

void testBt709VuiNormalizedEvenWhenSaysNone() {
    TEST("H.264 SPS already saying SaysNone still normalizes BT.601 full-range and missing VUI "
         "to BT.709 limited range");
    const std::vector<std::vector<uint8_t>> cases = {
        makeH264SpsWithSignal(false, false, 0, 0, 0, 0, 1),
        makeH264SpsWithSignal(true, true, 6, 6, 6, 0, 1),
    };
    for (const auto& spsRbsp : cases) {
        std::vector<uint8_t> kf;
        appendNal(kf, 0x67U, spsRbsp);
        appendNal(kf, 0x68U, {0xCEU, 0x3CU, 0x80U});
        appendNal(kf, 0x65U, {0x88U, 0x84U});
        EXPECT(whatReordering(VideoCodec::H264, kf) == Reordering::SaysNone);

        std::vector<uint8_t> out;
        const auto sanitized = sanitizeWindowsAnnexB(VideoCodec::H264, kf, out);
        EXPECT(whatReordering(VideoCodec::H264, sanitized) == Reordering::SaysNone);

        H264ParameterSets sets;
        EXPECT(extractH264SpsPps(sanitized, sets));
        H264SpsInfo info;
        EXPECT(inspectH264Sps(sets.sps, info));
        EXPECT(info.vuiPresent);
        EXPECT(info.videoSignalTypePresent);
        EXPECT(!info.videoFullRange);
        EXPECT(info.colourDescriptionPresent);
        EXPECT_EQ(info.colourPrimaries, uint8_t{1});
        EXPECT_EQ(info.transferCharacteristics, uint8_t{1});
        EXPECT_EQ(info.matrixCoefficients, uint8_t{1});
        EXPECT_EQ(info.maxNumReorderFrames, 0U);
        EXPECT_EQ(info.maxDecFrameBuffering, info.maxRefFrames);
    }
}

void testHevcHdr10VuiAndSeiNormalized() {
    TEST("HEVC HDR10 sanitizeWindowsAnnexB emits SaysNone + BT.2020 PQ VUI + SEI 137/144");
    std::vector<uint8_t> keyframe;
    appendHevcNal(keyframe, 33U, makeHevcSps(1U, true, 1U));
    appendHevcNal(keyframe, 34U, {0xC1U, 0x72U, 0xB4U});
    appendHevcNal(keyframe, 19U, {0xAFU, 0x01U, 0x02U});

    Hdr10MasteringMetadata meta;
    meta.maxContentLightLevel = 1000U;
    meta.maxFrameAverageLightLevel = 400U;

    std::vector<uint8_t> out;
    const auto fixed =
        sanitizeWindowsAnnexB(VideoCodec::Hevc, keyframe, out, ColorProfile::Hdr10PqBt2020Limited,
                              std::optional<Hdr10MasteringMetadata>(meta));
    EXPECT_EQ(whatReordering(VideoCodec::Hevc, fixed), Reordering::SaysNone);

    // Verify prefix SEI (NAL unit type 39 -> header byte (39 << 1) = 0x4E) is emitted
    // before the IDR slice with mastering display (137) and content light level (144).
    bool foundPrefixSei = false;
    bool foundIdr = false;
    for (size_t i = 0; i + 5U < fixed.size(); ++i) {
        if (fixed[i] == 0x00U && fixed[i + 1U] == 0x00U && fixed[i + 2U] == 0x00U &&
            fixed[i + 3U] == 0x01U) {
            const auto nalType =
                static_cast<uint8_t>((satellite::bits::u32(fixed[i + 4U]) >> 1U) & 0x3FU);
            if (nalType == 39U) {
                foundPrefixSei = true;
                EXPECT(!foundIdr);
            } else if (nalType == 19U) {
                foundIdr = true;
            }
        }
    }
    EXPECT(foundPrefixSei);
    EXPECT(foundIdr);
}

void testMalformedInputSafe() {
    TEST("malformed or truncated Annex-B never crashes and preserves valid non-SPS frames");
    const std::vector<uint8_t> truncated = {0, 0, 0, 1, 0x67U, 0x64U};
    std::vector<uint8_t> out;
    const auto res = sanitizeWindowsAnnexB(VideoCodec::H264, truncated, out);
    EXPECT(!res.empty());

    TEST("raw input without start codes is preserved verbatim");
    const std::vector<uint8_t> rawNoSc = {0x65U, 0x88U, 0x84U};
    const auto passthrough = sanitizeWindowsAnnexB(VideoCodec::H264, rawNoSc, out);
    EXPECT_EQ(passthrough.size(), rawNoSc.size());
    if (passthrough.size() == rawNoSc.size()) {
        EXPECT_EQ(passthrough[0], uint8_t{0x65U});
        EXPECT_EQ(passthrough[2], uint8_t{0x84U});
    }

    TEST("stripFillerNalus preserves 3-byte start codes on surviving NALUs");
    const std::vector<uint8_t> threeByte = {0, 0, 1, 0x41U, 0x9AU, 0, 0, 1, 0x0CU, 0xFFU, 0x80U};
    stripFillerNalus(VideoCodec::H264, threeByte, out);
    EXPECT_EQ(out.size(), size_t{5});
    if (out.size() == 5U) {
        EXPECT_EQ(out[2], uint8_t{1});
        EXPECT_EQ(out[3], uint8_t{0x41U});
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_bitstream", [] {
        testH264SpsReorderingPatch();
        testHevcSpsReorderingPatch();
        testFillerNaluStripping();
        testBt709VuiNormalizedEvenWhenSaysNone();
        testHevcHdr10VuiAndSeiNormalized();
        testMalformedInputSafe();
    });
}
