// SPDX-License-Identifier: LGPL-3.0-or-later

// Length-prefixed (AVCC/HVCC) to Annex B conversion, filler NALU stripping, and
// access-unit validation for VideoToolbox bitstreams, delegating Annex B/VUI
// parsing and low-latency SPS patching to core/screen/bitstream_vui.h.
#pragma once

#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_params.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen {

inline constexpr uint8_t H264_NAL_SLICE_NON_IDR = 1U;
inline constexpr uint8_t H264_NAL_SLICE_IDR = 5U;

using AnnexBNalSlice = NalSlice;

inline std::vector<uint8_t> annexBToRbsp(std::span<const uint8_t> nal) { return nalToRbsp(nal); }

inline std::vector<uint8_t> rbspToAnnexB(std::span<const uint8_t> rbsp) { return rbspToNal(rbsp); }

// Converts a length-prefixed AVCC/HVCC sample buffer into an Annex B access unit
// inside `out` (reusing its capacity). Strips filler NALUs (H.264 type 12, HEVC
// type 38). When `isKeyframe` is true, prepends `parameterSets` ahead of the
// slices, ensures every SPS states no frame reordering and matches `colorProfile`,
// and appends HEVC Mastering Display (SEI 137) + Content Light Level (SEI 144)
// when `colorProfile == ColorProfile::Hdr10PqBt2020Limited` and `hdr10Metadata`
// is provided.
bool convertLengthPrefixedToAnnexB(
    VideoCodec codec, std::span<const uint8_t> sampleData, uint32_t nalLengthSize,
    std::span<const std::span<const uint8_t>> parameterSets, bool isKeyframe,
    std::vector<uint8_t>& out, ColorProfile colorProfile = ColorProfile::SdrBt709Limited,
    std::optional<Hdr10MasteringMetadata> hdr10Metadata = std::nullopt);

// Verifies that `accessUnit` is a well-formed Annex B access unit for `codec`:
// non-empty, starts with a start code, contains at least one VCL picture NALU,
// and when `expectKeyframe` is true carries parameter sets ahead of an IDR/IRAP
// slice with SPS headers declaring no reordering.
bool isValidAnnexBAccessUnit(VideoCodec codec, std::span<const uint8_t> accessUnit,
                             bool expectKeyframe) noexcept;

} // namespace satellite::screen
