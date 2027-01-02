// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_bitstream.h"

#include "core/screen/bitstream_vui_internal.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace satellite::screen::linuxos {

namespace {

using detail::appendEscapedAnnexBNal;
using detail::FixedBitWriter;
using detail::isH264HighProfile;

void writeBt709VuiZeroReorder(FixedBitWriter& out, uint32_t maxRefFrames) noexcept {
    out.writeFlag(false); // aspect_ratio_info_present_flag
    out.writeFlag(false); // overscan_info_present_flag
    out.writeFlag(true);  // video_signal_type_present_flag
    out.writeBits(VUI_VIDEO_FORMAT_UNSPECIFIED, 3U);
    out.writeFlag(false); // video_full_range_flag = 0 (limited range)
    out.writeFlag(true);  // colour_description_present_flag
    out.writeBits(VUI_COLOUR_BT709, 8U);
    out.writeBits(VUI_COLOUR_BT709, 8U);
    out.writeBits(VUI_COLOUR_BT709, 8U);
    out.writeFlag(false); // chroma_loc_info_present_flag
    out.writeFlag(false); // timing_info_present_flag
    out.writeFlag(false); // nal_hrd_parameters_present_flag
    out.writeFlag(false); // vcl_hrd_parameters_present_flag
    out.writeFlag(false); // pic_struct_present_flag
    out.writeFlag(true);  // bitstream_restriction_flag
    out.writeFlag(true);  // motion_vectors_over_pic_boundaries_flag
    out.writeUe(0U);      // max_bytes_per_pic_denom
    out.writeUe(0U);      // max_bits_per_mb_denom
    out.writeUe(15U);     // log2_max_mv_length_horizontal
    out.writeUe(15U);     // log2_max_mv_length_vertical
    out.writeUe(0U);      // max_num_reorder_frames = 0
    out.writeUe(maxRefFrames);
}

} // namespace

bool sanitizeAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                    ColorProfile colorProfile,
                    std::optional<Hdr10MasteringMetadata> hdr10Metadata) {
    out.clear();
    if (annexB.empty()) return false;

    NormalizeOptions opts{};
    opts.codec = codec;
    opts.inputFormat = BitstreamFormat::AnnexB;
    opts.stripAudAndFiller = true;
    opts.patchSps = true;
    opts.colorProfile = colorProfile;
    opts.hdr10Metadata = hdr10Metadata;
    return normalizeAccessUnit(annexB, opts, out) && !out.empty();
}

std::vector<uint8_t> buildH264SpsNal(const PackedHeaderParams& params) {
    const uint32_t width = std::max(params.width, 16U);
    const uint32_t height = std::max(params.height, 16U);
    const uint32_t mbW = (width + 15U) / 16U;
    const uint32_t mbH = (height + 15U) / 16U;
    const uint32_t cropRight = (mbW * 16U - width) / 2U;
    const uint32_t cropBottom = (mbH * 16U - height) / 2U;
    const uint32_t refs = std::max(params.maxRefFrames, 1U);
    const uint32_t constraint = (params.profileIdc == 66U) ? 0xC0U : 0x00U;

    FixedBitWriter w;
    w.writeBits(params.profileIdc, 8U);
    w.writeBits(constraint, 8U);
    w.writeBits(params.levelIdc, 8U);
    w.writeUe(0U); // seq_parameter_set_id
    if (isH264HighProfile(static_cast<uint8_t>(params.profileIdc))) {
        w.writeUe(1U);      // chroma_format_idc = 4:2:0
        w.writeUe(0U);      // bit_depth_luma_minus8
        w.writeUe(0U);      // bit_depth_chroma_minus8
        w.writeFlag(false); // qpprime_y_zero_transform_bypass_flag
        w.writeFlag(false); // seq_scaling_matrix_present_flag
    }
    w.writeUe(0U);      // log2_max_frame_num_minus4 = 0 (max 16)
    w.writeUe(2U);      // pic_order_cnt_type = 2 (no reordering)
    w.writeUe(refs);    // max_num_ref_frames
    w.writeFlag(false); // gaps_in_frame_num_value_allowed_flag
    w.writeUe(mbW - 1U);
    w.writeUe(mbH - 1U);
    w.writeFlag(true); // frame_mbs_only_flag = 1
    w.writeFlag(true); // direct_8x8_inference_flag = 1
    const bool cropped = cropRight != 0U || cropBottom != 0U;
    w.writeFlag(cropped);
    if (cropped) {
        w.writeUe(0U);
        w.writeUe(cropRight);
        w.writeUe(0U);
        w.writeUe(cropBottom);
    }
    w.writeFlag(true); // vui_parameters_present_flag
    writeBt709VuiZeroReorder(w, refs);
    w.writeRbspTrailingBits();

    std::vector<uint8_t> out;
    const std::array<uint8_t, 1> header = {0x67U};
    appendEscapedAnnexBNal(header, w.bytes(), out);
    return out;
}

std::vector<uint8_t> buildH264PpsNal(const PackedHeaderParams& params) {
    FixedBitWriter w;
    w.writeUe(0U); // pic_parameter_set_id
    w.writeUe(0U); // seq_parameter_set_id
    w.writeFlag(params.cabac && params.profileIdc != 66U);
    w.writeFlag(false);  // bottom_field_pic_order_in_frame_present_flag
    w.writeUe(0U);       // num_slice_groups_minus1
    w.writeUe(0U);       // num_ref_idx_l0_default_active_minus1
    w.writeUe(0U);       // num_ref_idx_l1_default_active_minus1
    w.writeFlag(false);  // weighted_pred_flag
    w.writeBits(0U, 2U); // weighted_bipred_idc
    w.writeSe(static_cast<int32_t>(params.initQp) - 26);
    w.writeSe(static_cast<int32_t>(params.initQp) - 26);
    w.writeSe(0);       // chroma_qp_index_offset
    w.writeFlag(true);  // deblocking_filter_control_present_flag
    w.writeFlag(false); // constrained_intra_pred_flag
    w.writeFlag(false); // redundant_pic_cnt_present_flag
    if (params.profileIdc >= 100U) {
        w.writeFlag(true);  // transform_8x8_mode_flag
        w.writeFlag(false); // pic_scaling_matrix_present_flag
        w.writeSe(0);       // second_chroma_qp_index_offset
    }
    w.writeRbspTrailingBits();

    std::vector<uint8_t> out;
    const std::array<uint8_t, 1> header = {0x68U};
    appendEscapedAnnexBNal(header, w.bytes(), out);
    return out;
}

std::vector<uint8_t> buildHevcVpsNal(const PackedHeaderParams& params) {
    FixedBitWriter w;
    w.writeBits(0U, 4U); // vps_video_parameter_set_id
    w.writeFlag(true);   // vps_base_layer_internal_flag
    w.writeFlag(true);   // vps_base_layer_available_flag
    w.writeBits(0U, 6U); // vps_max_layers_minus1
    w.writeBits(0U, 3U); // vps_max_sub_layers_minus1
    w.writeFlag(true);   // vps_temporal_id_nesting_flag
    w.writeBits(0xFFFFU, 16U);
    // profile_tier_level (Main = 1, Main10 = 2, progressive, levelIdc)
    const uint32_t hevcProfileIdc = params.hdr10 ? 2U : 1U;
    const uint32_t profileCompat = params.hdr10 ? 0x20000000U : 0x60000000U;
    w.writeBits(0U, 2U); // general_profile_space
    w.writeFlag(false);  // general_tier_flag
    w.writeBits(hevcProfileIdc, 5U);
    w.writeBits(profileCompat, 32U);
    w.writeBits64(0x900000000000ULL, 48U);
    w.writeBits(params.levelIdc, 8U);
    w.writeFlag(false); // vps_sub_layer_ordering_info_present_flag
    w.writeUe(std::max(params.maxRefFrames, 1U));
    w.writeUe(0U); // vps_max_num_reorder_pics = 0
    w.writeUe(0U); // vps_max_latency_increase_plus1
    w.writeBits(0U, 6U);
    w.writeUe(0U);
    w.writeFlag(false); // vps_timing_info_present_flag
    w.writeFlag(false); // vps_extension_flag
    w.writeRbspTrailingBits();

    std::vector<uint8_t> out;
    const std::array<uint8_t, 2> header = {0x40U, 0x01U}; // NAL type 32 (VPS)
    appendEscapedAnnexBNal(header, w.bytes(), out);
    return out;
}

std::vector<uint8_t> buildHevcSpsNal(const PackedHeaderParams& params) {
    const uint32_t width = std::max(params.width, 64U);
    const uint32_t height = std::max(params.height, 64U);
    const uint32_t alignedW = (width + 7U) & ~7U;
    const uint32_t alignedH = (height + 7U) & ~7U;
    const uint32_t refs = std::max(params.maxRefFrames, 1U);

    FixedBitWriter w;
    w.writeBits(0U, 4U); // sps_video_parameter_set_id
    w.writeBits(0U, 3U); // sps_max_sub_layers_minus1
    w.writeFlag(true);   // sps_temporal_id_nesting_flag
    // profile_tier_level (Main = 1, Main10 = 2)
    const uint32_t hevcProfileIdc = params.hdr10 ? 2U : 1U;
    const uint32_t profileCompat = params.hdr10 ? 0x20000000U : 0x60000000U;
    w.writeBits(0U, 2U);
    w.writeFlag(false);
    w.writeBits(hevcProfileIdc, 5U);
    w.writeBits(profileCompat, 32U);
    w.writeBits64(0x900000000000ULL, 48U);
    w.writeBits(params.levelIdc, 8U);
    w.writeUe(0U); // sps_seq_parameter_set_id
    w.writeUe(1U); // chroma_format_idc = 4:2:0
    w.writeUe(alignedW);
    w.writeUe(alignedH);
    const bool cropped = alignedW != width || alignedH != height;
    w.writeFlag(cropped);
    if (cropped) {
        w.writeUe(0U);
        w.writeUe((alignedW - width) / 2U);
        w.writeUe(0U);
        w.writeUe((alignedH - height) / 2U);
    }
    const uint32_t bitDepthMinus8 = params.hdr10 ? 2U : 0U;
    w.writeUe(bitDepthMinus8); // bit_depth_luma_minus8
    w.writeUe(bitDepthMinus8); // bit_depth_chroma_minus8
    w.writeUe(4U);             // log2_max_pic_order_cnt_lsb_minus4
    w.writeFlag(false);        // sps_sub_layer_ordering_info_present_flag
    w.writeUe(refs);
    w.writeUe(0U);      // sps_max_num_reorder_pics = 0
    w.writeUe(0U);      // sps_max_latency_increase_plus1
    w.writeUe(0U);      // log2_min_luma_coding_block_size_minus3 (8x8)
    w.writeUe(3U);      // log2_diff_max_min_luma_coding_block_size (64x64)
    w.writeUe(0U);      // log2_min_luma_transform_block_size_minus2 (4x4)
    w.writeUe(3U);      // log2_diff_max_min_luma_transform_block_size (32x32)
    w.writeUe(0U);      // max_transform_hierarchy_depth_inter
    w.writeUe(0U);      // max_transform_hierarchy_depth_intra
    w.writeFlag(false); // scaling_list_enabled_flag
    w.writeFlag(false); // amp_enabled_flag
    w.writeFlag(false); // sample_adaptive_offset_enabled_flag
    w.writeFlag(false); // pcm_enabled_flag
    w.writeUe(0U);      // num_short_term_ref_pic_sets
    w.writeFlag(false); // long_term_ref_pics_present_flag
    w.writeFlag(false); // sps_temporal_mvp_enabled_flag
    w.writeFlag(true);  // strong_intra_smoothing_enabled_flag
    w.writeFlag(true);  // vui_parameters_present_flag
    w.writeFlag(false); // aspect_ratio_info_present_flag
    w.writeFlag(false); // overscan_info_present_flag
    w.writeFlag(true);  // video_signal_type_present_flag
    w.writeBits(VUI_VIDEO_FORMAT_UNSPECIFIED, 3U);
    w.writeFlag(false); // video_full_range_flag = 0 (limited range)
    w.writeFlag(true);  // colour_description_present_flag
    w.writeBits(params.hdr10 ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709, 8U);
    w.writeBits(params.hdr10 ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709, 8U);
    w.writeBits(params.hdr10 ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709, 8U);
    w.writeFlag(false); // chroma_loc_info_present_flag
    w.writeFlag(false); // neutral_chroma_indication_flag
    w.writeFlag(false); // field_seq_flag
    w.writeFlag(false); // frame_field_info_present_flag
    w.writeFlag(false); // default_display_window_flag
    w.writeFlag(false); // vui_timing_info_present_flag
    w.writeFlag(false); // bitstream_restriction_flag
    w.writeFlag(false); // sps_extension_present_flag
    w.writeRbspTrailingBits();

    std::vector<uint8_t> out;
    const std::array<uint8_t, 2> header = {0x42U, 0x01U}; // NAL type 33 (SPS)
    appendEscapedAnnexBNal(header, w.bytes(), out);
    return out;
}

std::vector<uint8_t> buildHevcPpsNal(const PackedHeaderParams& params) {
    FixedBitWriter w;
    w.writeUe(0U);       // pps_pic_parameter_set_id
    w.writeUe(0U);       // pps_seq_parameter_set_id
    w.writeFlag(false);  // dependent_slice_segments_enabled_flag
    w.writeFlag(false);  // output_flag_present_flag
    w.writeBits(0U, 3U); // num_extra_slice_header_bits
    w.writeFlag(false);  // sign_data_hiding_enabled_flag
    w.writeFlag(false);  // cabac_init_present_flag
    w.writeUe(0U);       // num_ref_idx_l0_default_active_minus1
    w.writeUe(0U);       // num_ref_idx_l1_default_active_minus1
    w.writeSe(static_cast<int32_t>(params.initQp) - 26);
    w.writeFlag(false); // constrained_intra_pred_flag
    w.writeFlag(false); // transform_skip_enabled_flag
    w.writeFlag(false); // cu_qp_delta_enabled_flag
    w.writeSe(0);       // pps_cb_qp_offset
    w.writeSe(0);       // pps_cr_qp_offset
    w.writeFlag(false); // pps_slice_chroma_qp_offsets_present_flag
    w.writeFlag(false); // weighted_pred_flag
    w.writeFlag(false); // weighted_bipred_flag
    w.writeFlag(false); // transquant_bypass_enabled_flag
    w.writeFlag(false); // tiles_enabled_flag
    w.writeFlag(false); // entropy_coding_sync_enabled_flag
    w.writeFlag(true);  // pps_loop_filter_across_slices_enabled_flag
    w.writeFlag(false); // deblocking_filter_control_present_flag
    w.writeFlag(false); // pps_scaling_list_data_present_flag
    w.writeFlag(false); // lists_modification_present_flag
    w.writeUe(0U);      // log2_parallel_merge_level_minus2
    w.writeFlag(false); // slice_segment_header_extension_present_flag
    w.writeFlag(false); // pps_extension_present_flag
    w.writeRbspTrailingBits();

    std::vector<uint8_t> out;
    const std::array<uint8_t, 2> header = {0x44U, 0x01U}; // NAL type 34 (PPS)
    appendEscapedAnnexBNal(header, w.bytes(), out);
    return out;
}

} // namespace satellite::screen::linuxos
