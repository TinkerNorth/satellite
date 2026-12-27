// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Annex-B H.264 and HEVC bitstream utilities for Linux video encoders:
//   - strips filler NAL units (H.264 type 12, HEVC FD_NUT type 38),
//   - patches H.264 and HEVC SPS headers so max_num_reorder_frames /
//     sps_max_num_reorder_pics == 0 and max_dec_frame_buffering <= max_num_ref_frames,
//     guaranteeing whatReordering() == Reordering::SaysNone on every driver,
//   - synthesizes minimal low-latency BT.709 limited-range SPS/PPS/VPS NAL units
//     for VA-API packed header submission.
#pragma once

#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_params.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen::linuxos {

struct PackedHeaderParams {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t profileIdc = 100; // H.264 High (100), Main (77), Constrained Baseline (66)
    uint32_t levelIdc = 42;    // H.264 4.2 or HEVC level*3 (e.g. 120 = 4.0, 150 = 5.0)
    uint32_t maxRefFrames = 1;
    uint8_t initQp = 26;
    bool cabac = true;
    bool hdr10 = false; // HEVC Main10 (10-bit BT.2020 PQ limited)
};

// Rewrites an Annex-B access unit into `out` (reusing its capacity without
// reallocating once warm): strips filler NALUs, patches every base-layer SPS
// to declare zero picture reordering and bounded DPB buffering (matching
// `colorProfile`), and injects HEVC Mastering Display / Content Light Level
// SEI 137/144 when `colorProfile == ColorProfile::Hdr10PqBt2020Limited` and
// `hdr10Metadata` is supplied.
// Returns true if output was written cleanly; on malformed input still copies
// surviving non-filler NALUs safely.
bool sanitizeAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                    ColorProfile colorProfile = ColorProfile::SdrBt709Limited,
                    std::optional<Hdr10MasteringMetadata> hdr10Metadata = std::nullopt);

// Builds Annex-B (00 00 00 01 prefixed) low-latency parameter sets for VA-API
// packed headers, declaring BT.709 limited-range color and zero reordering.
std::vector<uint8_t> buildH264SpsNal(const PackedHeaderParams& params);
std::vector<uint8_t> buildH264PpsNal(const PackedHeaderParams& params);
std::vector<uint8_t> buildHevcVpsNal(const PackedHeaderParams& params);
std::vector<uint8_t> buildHevcSpsNal(const PackedHeaderParams& params);
std::vector<uint8_t> buildHevcPpsNal(const PackedHeaderParams& params);

} // namespace satellite::screen::linuxos
