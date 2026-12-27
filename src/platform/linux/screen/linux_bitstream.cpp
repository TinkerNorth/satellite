// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_bitstream.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

namespace satellite::screen::linuxos {

namespace {

using Unit = std::span<const uint8_t>;

constexpr std::array<uint8_t, 3> START_CODE_3 = {0, 0, 1};
constexpr std::array<uint8_t, 4> START_CODE_4 = {0, 0, 0, 1};
constexpr uint8_t EPB_BYTE = 0x03;
constexpr size_t STACK_RBSP_CAP = 1024U;

// Strips emulation prevention bytes (00 00 03 -> 00 00) from a NAL payload into
// a stack-allocated fixed buffer (zero heap allocs) and computes exact RBSP bit length.
struct Rbsp {
    std::array<uint8_t, STACK_RBSP_CAP> bytes{};
    size_t size = 0;
    size_t bitLength = 0;
    bool valid = false;
};

Rbsp decodeRbsp(Unit payload) noexcept {
    Rbsp out;
    uint32_t zeros = 0;
    for (const uint8_t b : payload) {
        if (zeros == 2 && b == EPB_BYTE) {
            zeros = 0;
            continue;
        }
        if (out.size >= out.bytes.size()) return out;
        out.bytes[out.size++] = b;
        zeros = b == 0 ? std::min(zeros + 1, 2U) : 0;
    }
    // Trim trailing zero bytes after the RBSP stop-bit byte.
    while (out.size > 0 && out.bytes[out.size - 1U] == 0) out.size--;
    if (out.size == 0) return out;
    const uint8_t last = out.bytes[out.size - 1U];
    uint32_t trailingZeros = 0;
    while (trailingZeros < 8 && ((bits::u32(last) >> trailingZeros) & 1U) == 0) { trailingZeros++; }
    if (trailingZeros >= 8) return out;
    out.bitLength = (out.size - 1U) * 8U + (7U - trailingZeros);
    out.valid = true;
    return out;
}

class RbspReader {
  public:
    explicit RbspReader(const Rbsp& rbsp) noexcept
        : bytes_(rbsp.bytes.data(), rbsp.size), bitLength_(rbsp.bitLength) {}

    bool good() const noexcept { return good_; }
    size_t pos() const noexcept { return pos_; }
    size_t remaining() const noexcept { return pos_ <= bitLength_ ? bitLength_ - pos_ : 0; }

    uint32_t bit() noexcept {
        if (pos_ >= bitLength_) {
            good_ = false;
            return 0;
        }
        const uint8_t b = bytes_[pos_ / 8];
        const uint32_t shift = 7U - static_cast<uint32_t>(pos_ % 8);
        pos_++;
        return (bits::u32(b) >> shift) & 1U;
    }

    uint32_t u(uint32_t count) noexcept {
        uint32_t v = 0;
        for (uint32_t i = 0; i < count; i++) v = (v << 1U) | bit();
        return v;
    }

    uint32_t ue() noexcept {
        constexpr uint32_t MAX_ZEROS = 31;
        uint32_t zeros = 0;
        while (good_ && bit() == 0) {
            zeros++;
            if (zeros > MAX_ZEROS) {
                good_ = false;
                return 0;
            }
        }
        if (!good_) return 0;
        return ((1U << zeros) - 1U) + u(zeros);
    }

    void skipUe() noexcept {
        if (ue() == UINT32_MAX && !good_) return;
    }

    int64_t se() noexcept {
        const int64_t coded = ue();
        return coded % 2 != 0 ? (coded + 1) / 2 : -(coded / 2);
    }

  private:
    std::span<const uint8_t> bytes_;
    size_t bitLength_ = 0;
    size_t pos_ = 0;
    bool good_ = true;
};

class RbspWriter {
  public:
    void bit(uint32_t v) noexcept {
        cur_ = static_cast<uint8_t>((bits::u32(cur_) << 1U) | (v & 1U));
        fill_++;
        if (fill_ == 8) {
            if (size_ < bytes_.size()) {
                bytes_[size_++] = cur_;
            } else {
                overflow_ = true;
            }
            cur_ = 0;
            fill_ = 0;
        }
    }

    void u(uint32_t count, uint64_t value) noexcept {
        for (uint32_t i = count; i > 0; i--) {
            bit(static_cast<uint32_t>((value >> (i - 1U)) & 1ULL));
        }
    }

    void ue(uint32_t value) noexcept {
        const uint64_t coded = uint64_t{value} + 1ULL;
        uint32_t zeros = 0;
        while ((coded >> (zeros + 1U)) != 0) zeros++;
        u(zeros, 0);
        u(zeros + 1U, coded);
    }

    void se(int32_t value) noexcept {
        const uint32_t mapped =
            value > 0 ? static_cast<uint32_t>(value) * 2U - 1U : static_cast<uint32_t>(-value) * 2U;
        ue(mapped);
    }

    bool appendTrailingBits() noexcept {
        bit(1);
        while (fill_ != 0) bit(0);
        return !overflow_;
    }

    bool overflow() const noexcept { return overflow_; }

    void emitEscapedInto(std::vector<uint8_t>& out) const {
        uint32_t zeros = 0;
        for (size_t i = 0; i < size_; ++i) {
            const uint8_t b = bytes_[i];
            if (zeros == 2 && b <= EPB_BYTE) {
                out.push_back(EPB_BYTE);
                zeros = 0;
            }
            out.push_back(b);
            zeros = b == 0 ? std::min(zeros + 1, 2U) : 0;
        }
    }

  private:
    std::array<uint8_t, STACK_RBSP_CAP> bytes_{};
    size_t size_ = 0;
    uint8_t cur_ = 0;
    uint32_t fill_ = 0;
    bool overflow_ = false;
};

uint32_t copyU(RbspReader& in, RbspWriter& out, uint32_t bitsCount) {
    const uint32_t v = in.u(bitsCount);
    out.u(bitsCount, v);
    return v;
}

bool copyFlag(RbspReader& in, RbspWriter& out) { return copyU(in, out, 1) != 0; }

uint32_t copyUe(RbspReader& in, RbspWriter& out) {
    const uint32_t v = in.ue();
    out.ue(v);
    return v;
}

void copySe(RbspReader& in, RbspWriter& out) {
    const int64_t v = in.se();
    out.se(static_cast<int32_t>(v));
}

bool h264HasChromaFormat(uint32_t profile) noexcept {
    constexpr std::array<uint32_t, 13> PROFILES = {100, 110, 122, 244, 44,  83, 86,
                                                   118, 128, 138, 139, 134, 135};
    return std::find(PROFILES.begin(), PROFILES.end(), profile) != PROFILES.end();
}

void copyH264ScalingList(RbspReader& in, RbspWriter& out, uint32_t size) {
    int64_t last = 8;
    int64_t next = 8;
    for (uint32_t i = 0; i < size && in.good(); i++) {
        if (next != 0) {
            const int64_t delta = in.se();
            out.se(static_cast<int32_t>(delta));
            next = (last + delta + 256) % 256;
        }
        if (next != 0) last = next;
    }
}

void copyH264Hrd(RbspReader& in, RbspWriter& out) {
    const uint32_t cpbCntMinus1 = copyUe(in, out);
    if (cpbCntMinus1 > 31) return;
    copyU(in, out, 8);
    for (uint32_t i = 0; i <= cpbCntMinus1 && in.good(); i++) {
        copyUe(in, out);
        copyUe(in, out);
        copyFlag(in, out);
    }
    copyU(in, out, 20);
}

void writeH264ZeroReorderRestrictions(RbspWriter& out, uint32_t maxRefFrames) {
    out.u(1, 1); // motion_vectors_over_pic_boundaries_flag
    out.ue(0);   // max_bytes_per_pic_denom
    out.ue(0);   // max_bits_per_mb_denom
    out.ue(15);  // log2_max_mv_length_horizontal
    out.ue(15);  // log2_max_mv_length_vertical
    out.ue(0);   // max_num_reorder_frames = 0
    out.ue(maxRefFrames);
}

void writeBt709VuiZeroReorder(RbspWriter& out, uint32_t maxRefFrames) {
    out.u(1, 0); // aspect_ratio_info_present_flag
    out.u(1, 0); // overscan_info_present_flag
    out.u(1, 1); // video_signal_type_present_flag
    out.u(3, 5); // video_format = unspecified
    out.u(1, 0); // video_full_range_flag = 0 (limited range)
    out.u(1, 1); // colour_description_present_flag
    out.u(8, 1); // colour_primaries = BT.709
    out.u(8, 1); // transfer_characteristics = BT.709
    out.u(8, 1); // matrix_coefficients = BT.709
    out.u(1, 0); // chroma_loc_info_present_flag
    out.u(1, 0); // timing_info_present_flag
    out.u(1, 0); // nal_hrd_parameters_present_flag
    out.u(1, 0); // vcl_hrd_parameters_present_flag
    out.u(1, 0); // pic_struct_present_flag
    out.u(1, 1); // bitstream_restriction_flag
    writeH264ZeroReorderRestrictions(out, maxRefFrames);
}

bool patchH264Sps(Unit unit, std::vector<uint8_t>& dst) {
    if (unit.size() < 4) return false;
    const Rbsp rbsp = decodeRbsp(unit.subspan(1));
    if (!rbsp.valid) return false;

    RbspReader in(rbsp);
    RbspWriter out;
    const uint32_t profile = copyU(in, out, 8);
    copyU(in, out, 16);
    copyUe(in, out);
    if (h264HasChromaFormat(profile)) {
        const uint32_t chroma = copyUe(in, out);
        if (chroma == 3) copyFlag(in, out);
        copyUe(in, out);
        copyUe(in, out);
        copyFlag(in, out);
        if (copyFlag(in, out)) {
            const uint32_t lists = chroma == 3 ? 12U : 8U;
            for (uint32_t i = 0; i < lists && in.good(); i++) {
                if (copyFlag(in, out)) copyH264ScalingList(in, out, i < 6 ? 16U : 64U);
            }
        }
    }
    copyUe(in, out); // log2_max_frame_num_minus4
    const uint32_t pocType = copyUe(in, out);
    if (pocType == 0) {
        copyUe(in, out);
    } else if (pocType == 1) {
        copyFlag(in, out);
        copySe(in, out);
        copySe(in, out);
        const uint32_t cycle = copyUe(in, out);
        if (cycle > 255) return false;
        for (uint32_t i = 0; i < cycle && in.good(); i++) copySe(in, out);
    }
    const uint32_t refFrames = copyUe(in, out);
    copyFlag(in, out); // gaps_in_frame_num_value_allowed_flag
    copyUe(in, out);   // pic_width_in_mbs_minus1
    copyUe(in, out);   // pic_height_in_map_units_minus1
    if (!copyFlag(in, out)) copyFlag(in, out);
    copyFlag(in, out); // direct_8x8_inference_flag
    if (copyFlag(in, out)) {
        for (int s = 0; s < 4; s++) copyUe(in, out);
    }

    const bool hadVui = in.u(1) != 0;
    if (!in.good()) return false;

    out.u(1, 1); // vui_parameters_present_flag = 1
    if (!hadVui) {
        writeBt709VuiZeroReorder(out, refFrames);
    } else {
        if (copyFlag(in, out)) {
            const uint32_t aspectIdc = copyU(in, out, 8);
            if (aspectIdc == 255) copyU(in, out, 32);
        }
        if (copyFlag(in, out)) copyFlag(in, out);
        if (copyFlag(in, out)) {
            copyU(in, out, 4);
            if (copyFlag(in, out)) copyU(in, out, 24);
        }
        if (copyFlag(in, out)) {
            copyUe(in, out);
            copyUe(in, out);
        }
        if (copyFlag(in, out)) {
            copyU(in, out, 32);
            copyU(in, out, 32);
            copyFlag(in, out);
        }
        const bool nalHrd = copyFlag(in, out);
        if (nalHrd) copyH264Hrd(in, out);
        const bool vclHrd = copyFlag(in, out);
        if (vclHrd) copyH264Hrd(in, out);
        if (nalHrd || vclHrd) copyFlag(in, out);
        copyFlag(in, out); // pic_struct_present_flag

        const bool hadRestrictions = in.u(1) != 0;
        if (!in.good()) return false;
        out.u(1, 1); // bitstream_restriction_flag = 1
        if (!hadRestrictions) {
            writeH264ZeroReorderRestrictions(out, refFrames);
        } else {
            copyFlag(in, out);
            for (int k = 0; k < 4; k++) copyUe(in, out);
            in.skipUe(); // old max_num_reorder_frames
            in.skipUe(); // old max_dec_frame_buffering
            if (!in.good()) return false;
            out.ue(0);
            out.ue(refFrames);
        }
    }

    if (!in.good()) return false;
    if (!out.appendTrailingBits()) return false;
    dst.insert(dst.end(), START_CODE_4.begin(), START_CODE_4.end());
    dst.push_back(unit[0]);
    out.emitEscapedInto(dst);
    return true;
}

bool patchHevcSps(Unit unit, std::vector<uint8_t>& dst) {
    constexpr uint32_t MAX_ABOVE = 6;
    if (unit.size() < 4) return false;
    const Rbsp rbsp = decodeRbsp(unit.subspan(2));
    if (!rbsp.valid) return false;

    RbspReader in(rbsp);
    RbspWriter out;
    copyU(in, out, 4); // sps_video_parameter_set_id
    const uint32_t above = copyU(in, out, 3);
    if (above > MAX_ABOVE) return false;
    copyFlag(in, out); // sps_temporal_id_nesting_flag

    // profile_tier_level(1, above): 88 profile bits + 8 level bits.
    for (int k = 0; k < 3; k++) copyU(in, out, 32);
    if (above > 0) {
        std::array<bool, 8> prof{};
        std::array<bool, 8> lvl{};
        for (uint32_t i = 0; i < 8; i++) {
            const bool p = copyFlag(in, out);
            const bool l = copyFlag(in, out);
            prof[i] = p && i < above;
            lvl[i] = l && i < above;
        }
        for (uint32_t i = 0; i < above; i++) {
            if (prof[i]) {
                copyU(in, out, 32);
                copyU(in, out, 32);
                copyU(in, out, 24);
            }
            if (lvl[i]) copyU(in, out, 8);
        }
    }

    copyUe(in, out); // sps_seq_parameter_set_id
    const uint32_t chroma = copyUe(in, out);
    if (chroma == 3) copyFlag(in, out);
    copyUe(in, out); // pic_width_in_luma_samples
    copyUe(in, out); // pic_height_in_luma_samples
    if (copyFlag(in, out)) {
        for (int s = 0; s < 4; s++) copyUe(in, out);
    }
    copyUe(in, out); // bit_depth_luma_minus8
    copyUe(in, out); // bit_depth_chroma_minus8
    copyUe(in, out); // log2_max_pic_order_cnt_lsb_minus4

    const bool eachSubLayer = copyFlag(in, out);
    const uint32_t count = eachSubLayer ? above + 1U : 1U;
    for (uint32_t i = 0; i < count; i++) {
        copyUe(in, out); // sps_max_dec_pic_buffering_minus1
        in.skipUe();     // old sps_max_num_reorder_pics
        out.ue(0);
        in.skipUe(); // old sps_max_latency_increase_plus1
        out.ue(0);
    }
    if (!in.good()) return false;

    // Copy all remaining SPS tail bits verbatim up to the original stop bit.
    while (in.remaining() > 0) out.bit(in.bit());
    if (!out.appendTrailingBits()) return false;

    dst.insert(dst.end(), START_CODE_4.begin(), START_CODE_4.end());
    dst.push_back(unit[0]);
    dst.push_back(unit[1]);
    out.emitEscapedInto(dst);
    return true;
}

// Strips trailing zero padding bytes that belong to a following 4-byte start code.
Unit trimTrailingStartZeros(Unit unit) noexcept {
    size_t len = unit.size();
    while (len > 0 && unit[len - 1] == 0) len--;
    return unit.first(len);
}

std::optional<Unit> nextAnnexBUnit(Unit& stream) noexcept {
    const auto start =
        std::search(stream.begin(), stream.end(), START_CODE_3.begin(), START_CODE_3.end());
    if (start == stream.end()) return std::nullopt;
    stream = stream.subspan(static_cast<size_t>(start - stream.begin()) + START_CODE_3.size());
    const auto end =
        std::search(stream.begin(), stream.end(), START_CODE_3.begin(), START_CODE_3.end());
    Unit unit = stream.first(static_cast<size_t>(end - stream.begin()));
    stream = stream.subspan(unit.size());
    if (end != stream.end() && !unit.empty() && unit.back() == 0) {
        unit = unit.first(unit.size() - 1);
    }
    return unit;
}

bool isFillerNal(VideoCodec codec, Unit unit) noexcept {
    if (unit.empty()) return true;
    if (codec == VideoCodec::H264) {
        const uint32_t type = bits::u32(unit[0]) & 0x1FU;
        return type == 12U;
    }
    const uint32_t type = (bits::u32(unit[0]) >> 1U) & 0x3FU;
    return type == 38U;
}

bool isBaseLayerSps(VideoCodec codec, Unit unit) noexcept {
    if (unit.empty()) return false;
    if (codec == VideoCodec::H264) { return (bits::u32(unit[0]) & 0x1FU) == 7U; }
    if (unit.size() < 2) return false;
    const uint32_t type = (bits::u32(unit[0]) >> 1U) & 0x3FU;
    const uint32_t layerHigh = bits::u32(unit[0]) & 1U;
    const uint32_t layerLow = bits::u32(unit[1]) >> 3U;
    return type == 33U && layerHigh == 0 && layerLow == 0;
}

} // namespace

bool sanitizeAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                    ColorProfile colorProfile,
                    std::optional<Hdr10MasteringMetadata> hdr10Metadata) {
    out.clear();
    if (annexB.empty()) return false;

    if (codec == VideoCodec::Hevc && colorProfile == ColorProfile::Hdr10PqBt2020Limited) {
        NormalizeOptions opts{};
        opts.codec = VideoCodec::Hevc;
        opts.inputFormat = BitstreamFormat::AnnexB;
        opts.stripAudAndFiller = true;
        opts.patchSps = true;
        opts.colorProfile = ColorProfile::Hdr10PqBt2020Limited;
        opts.hdr10Metadata = hdr10Metadata;
        if (normalizeAccessUnit(annexB, opts, out) && !out.empty()) return true;
        out.clear();
    }

    Unit cursor = annexB;
    bool wroteAny = false;
    while (const std::optional<Unit> unitOpt = nextAnnexBUnit(cursor)) {
        const Unit unit = *unitOpt;
        if (unit.empty() || isFillerNal(codec, unit)) continue;

        if (isBaseLayerSps(codec, unit)) {
            const Unit clean = trimTrailingStartZeros(unit);
            const bool patched =
                codec == VideoCodec::H264 ? patchH264Sps(clean, out) : patchHevcSps(clean, out);
            if (patched) {
                wroteAny = true;
                continue;
            }
        }

        out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
        out.insert(out.end(), unit.begin(), unit.end());
        wroteAny = true;
    }
    return wroteAny;
}

std::vector<uint8_t> buildH264SpsNal(const PackedHeaderParams& params) {
    const uint32_t width = std::max(params.width, 16U);
    const uint32_t height = std::max(params.height, 16U);
    const uint32_t mbW = (width + 15U) / 16U;
    const uint32_t mbH = (height + 15U) / 16U;
    const uint32_t cropRight = (mbW * 16U - width) / 2U;
    const uint32_t cropBottom = (mbH * 16U - height) / 2U;
    const uint32_t refs = std::max(params.maxRefFrames, 1U);
    const uint32_t constraint = params.profileIdc == 66U ? 0xC0U : 0x00U;

    RbspWriter w;
    w.u(8, params.profileIdc);
    w.u(8, constraint);
    w.u(8, params.levelIdc);
    w.ue(0); // seq_parameter_set_id
    if (h264HasChromaFormat(params.profileIdc)) {
        w.ue(1);   // chroma_format_idc = 4:2:0
        w.ue(0);   // bit_depth_luma_minus8
        w.ue(0);   // bit_depth_chroma_minus8
        w.u(1, 0); // qpprime_y_zero_transform_bypass_flag
        w.u(1, 0); // seq_scaling_matrix_present_flag
    }
    w.ue(0);    // log2_max_frame_num_minus4 = 0 (max 16)
    w.ue(2);    // pic_order_cnt_type = 2 (no reordering)
    w.ue(refs); // max_num_ref_frames
    w.u(1, 0);  // gaps_in_frame_num_value_allowed_flag
    w.ue(mbW - 1U);
    w.ue(mbH - 1U);
    w.u(1, 1); // frame_mbs_only_flag = 1
    w.u(1, 1); // direct_8x8_inference_flag = 1
    const bool cropped = cropRight != 0 || cropBottom != 0;
    w.u(1, cropped ? 1U : 0U);
    if (cropped) {
        w.ue(0);
        w.ue(cropRight);
        w.ue(0);
        w.ue(cropBottom);
    }
    w.u(1, 1); // vui_parameters_present_flag
    writeBt709VuiZeroReorder(w, refs);
    w.appendTrailingBits();

    std::vector<uint8_t> out;
    out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
    out.push_back(0x67);
    w.emitEscapedInto(out);
    return out;
}

std::vector<uint8_t> buildH264PpsNal(const PackedHeaderParams& params) {
    RbspWriter w;
    w.ue(0); // pic_parameter_set_id
    w.ue(0); // seq_parameter_set_id
    w.u(1, params.cabac && params.profileIdc != 66U ? 1U : 0U);
    w.u(1, 0); // bottom_field_pic_order_in_frame_present_flag
    w.ue(0);   // num_slice_groups_minus1
    w.ue(0);   // num_ref_idx_l0_default_active_minus1
    w.ue(0);   // num_ref_idx_l1_default_active_minus1
    w.u(1, 0); // weighted_pred_flag
    w.u(2, 0); // weighted_bipred_idc
    w.se(static_cast<int32_t>(params.initQp) - 26);
    w.se(static_cast<int32_t>(params.initQp) - 26);
    w.se(0);   // chroma_qp_index_offset
    w.u(1, 1); // deblocking_filter_control_present_flag
    w.u(1, 0); // constrained_intra_pred_flag
    w.u(1, 0); // redundant_pic_cnt_present_flag
    if (params.profileIdc >= 100U) {
        w.u(1, 1); // transform_8x8_mode_flag
        w.u(1, 0); // pic_scaling_matrix_present_flag
        w.se(0);   // second_chroma_qp_index_offset
    }
    w.appendTrailingBits();

    std::vector<uint8_t> out;
    out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
    out.push_back(0x68);
    w.emitEscapedInto(out);
    return out;
}

std::vector<uint8_t> buildHevcVpsNal(const PackedHeaderParams& params) {
    RbspWriter w;
    w.u(4, 0); // vps_video_parameter_set_id
    w.u(1, 1); // vps_base_layer_internal_flag
    w.u(1, 1); // vps_base_layer_available_flag
    w.u(6, 0); // vps_max_layers_minus1
    w.u(3, 0); // vps_max_sub_layers_minus1
    w.u(1, 1); // vps_temporal_id_nesting_flag
    w.u(16, 0xFFFF);
    // profile_tier_level (Main = 1, Main10 = 2, progressive, levelIdc)
    const uint32_t hevcProfileIdc = params.hdr10 ? 2U : 1U;
    const uint64_t profileCompat = params.hdr10 ? 0x20000000ULL : 0x60000000ULL;
    w.u(2, 0); // general_profile_space
    w.u(1, 0); // general_tier_flag
    w.u(5, hevcProfileIdc);
    w.u(32, profileCompat);
    w.u(48, 0x900000000000ULL);
    w.u(8, params.levelIdc);
    w.u(1, 0); // vps_sub_layer_ordering_info_present_flag
    w.ue(std::max(params.maxRefFrames, 1U));
    w.ue(0); // vps_max_num_reorder_pics = 0
    w.ue(0); // vps_max_latency_increase_plus1
    w.u(6, 0);
    w.ue(0);
    w.u(1, 0); // vps_timing_info_present_flag
    w.u(1, 0); // vps_extension_flag
    w.appendTrailingBits();

    std::vector<uint8_t> out;
    out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
    out.push_back(0x40); // NAL type 32 (VPS)
    out.push_back(0x01);
    w.emitEscapedInto(out);
    return out;
}

std::vector<uint8_t> buildHevcSpsNal(const PackedHeaderParams& params) {
    const uint32_t width = std::max(params.width, 64U);
    const uint32_t height = std::max(params.height, 64U);
    const uint32_t alignedW = (width + 7U) & ~7U;
    const uint32_t alignedH = (height + 7U) & ~7U;
    const uint32_t refs = std::max(params.maxRefFrames, 1U);

    RbspWriter w;
    w.u(4, 0); // sps_video_parameter_set_id
    w.u(3, 0); // sps_max_sub_layers_minus1
    w.u(1, 1); // sps_temporal_id_nesting_flag
    // profile_tier_level (Main = 1, Main10 = 2)
    const uint32_t hevcProfileIdc = params.hdr10 ? 2U : 1U;
    const uint64_t profileCompat = params.hdr10 ? 0x20000000ULL : 0x60000000ULL;
    w.u(2, 0);
    w.u(1, 0);
    w.u(5, hevcProfileIdc);
    w.u(32, profileCompat);
    w.u(48, 0x900000000000ULL);
    w.u(8, params.levelIdc);
    w.ue(0); // sps_seq_parameter_set_id
    w.ue(1); // chroma_format_idc = 4:2:0
    w.ue(alignedW);
    w.ue(alignedH);
    const bool cropped = alignedW != width || alignedH != height;
    w.u(1, cropped ? 1U : 0U);
    if (cropped) {
        w.ue(0);
        w.ue((alignedW - width) / 2U);
        w.ue(0);
        w.ue((alignedH - height) / 2U);
    }
    const uint32_t bitDepthMinus8 = params.hdr10 ? 2U : 0U;
    w.ue(bitDepthMinus8); // bit_depth_luma_minus8
    w.ue(bitDepthMinus8); // bit_depth_chroma_minus8
    w.ue(4);              // log2_max_pic_order_cnt_lsb_minus4
    w.u(1, 0);            // sps_sub_layer_ordering_info_present_flag
    w.ue(refs);
    w.ue(0);   // sps_max_num_reorder_pics = 0
    w.ue(0);   // sps_max_latency_increase_plus1
    w.ue(0);   // log2_min_luma_coding_block_size_minus3 (8x8)
    w.ue(3);   // log2_diff_max_min_luma_coding_block_size (64x64)
    w.ue(0);   // log2_min_luma_transform_block_size_minus2 (4x4)
    w.ue(3);   // log2_diff_max_min_luma_transform_block_size (32x32)
    w.ue(0);   // max_transform_hierarchy_depth_inter
    w.ue(0);   // max_transform_hierarchy_depth_intra
    w.u(1, 0); // scaling_list_enabled_flag
    w.u(1, 0); // amp_enabled_flag
    w.u(1, 0); // sample_adaptive_offset_enabled_flag
    w.u(1, 0); // pcm_enabled_flag
    w.ue(0);   // num_short_term_ref_pic_sets
    w.u(1, 0); // long_term_ref_pics_present_flag
    w.u(1, 0); // sps_temporal_mvp_enabled_flag
    w.u(1, 1); // strong_intra_smoothing_enabled_flag
    w.u(1, 1); // vui_parameters_present_flag
    w.u(1, 0); // aspect_ratio_info_present_flag
    w.u(1, 0); // overscan_info_present_flag
    w.u(1, 1); // video_signal_type_present_flag
    w.u(3, 5); // video_format = unspecified
    w.u(1, 0); // video_full_range_flag = 0 (limited range)
    w.u(1, 1); // colour_description_present_flag
    w.u(8, params.hdr10 ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709);
    w.u(8, params.hdr10 ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709);
    w.u(8, params.hdr10 ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709);
    w.u(1, 0); // chroma_loc_info_present_flag
    w.u(1, 0); // neutral_chroma_indication_flag
    w.u(1, 0); // field_seq_flag
    w.u(1, 0); // frame_field_info_present_flag
    w.u(1, 0); // default_display_window_flag
    w.u(1, 0); // vui_timing_info_present_flag
    w.u(1, 0); // bitstream_restriction_flag
    w.u(1, 0); // sps_extension_present_flag
    w.appendTrailingBits();

    std::vector<uint8_t> out;
    out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
    out.push_back(0x42); // NAL type 33 (SPS)
    out.push_back(0x01);
    w.emitEscapedInto(out);
    return out;
}

std::vector<uint8_t> buildHevcPpsNal(const PackedHeaderParams& params) {
    RbspWriter w;
    w.ue(0);   // pps_pic_parameter_set_id
    w.ue(0);   // pps_seq_parameter_set_id
    w.u(1, 0); // dependent_slice_segments_enabled_flag
    w.u(1, 0); // output_flag_present_flag
    w.u(3, 0); // num_extra_slice_header_bits
    w.u(1, 0); // sign_data_hiding_enabled_flag
    w.u(1, 0); // cabac_init_present_flag
    w.ue(0);   // num_ref_idx_l0_default_active_minus1
    w.ue(0);   // num_ref_idx_l1_default_active_minus1
    w.se(static_cast<int32_t>(params.initQp) - 26);
    w.u(1, 0); // constrained_intra_pred_flag
    w.u(1, 0); // transform_skip_enabled_flag
    w.u(1, 0); // cu_qp_delta_enabled_flag
    w.se(0);   // pps_cb_qp_offset
    w.se(0);   // pps_cr_qp_offset
    w.u(1, 0); // pps_slice_chroma_qp_offsets_present_flag
    w.u(1, 0); // weighted_pred_flag
    w.u(1, 0); // weighted_bipred_flag
    w.u(1, 0); // transquant_bypass_enabled_flag
    w.u(1, 0); // tiles_enabled_flag
    w.u(1, 0); // entropy_coding_sync_enabled_flag
    w.u(1, 1); // pps_loop_filter_across_slices_enabled_flag
    w.u(1, 0); // deblocking_filter_control_present_flag
    w.u(1, 0); // pps_scaling_list_data_present_flag
    w.u(1, 0); // lists_modification_present_flag
    w.ue(0);   // log2_parallel_merge_level_minus2
    w.u(1, 0); // slice_segment_header_extension_present_flag
    w.u(1, 0); // pps_extension_present_flag
    w.appendTrailingBits();

    std::vector<uint8_t> out;
    out.insert(out.end(), START_CODE_4.begin(), START_CODE_4.end());
    out.push_back(0x44); // NAL type 34 (PPS)
    out.push_back(0x01);
    w.emitEscapedInto(out);
    return out;
}

} // namespace satellite::screen::linuxos
