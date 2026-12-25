// SPDX-License-Identifier: LGPL-3.0-or-later

// Length-prefixed (AVCC/HVCC) to Annex B conversion, filler NALU stripping, and
// SPS/VUI low-latency no-reordering patching for VideoToolbox bitstreams.
#pragma once

#include "core/screen/stream_params.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen {

inline constexpr uint8_t H264_NAL_SLICE_NON_IDR = 1U;
inline constexpr uint8_t H264_NAL_SLICE_IDR = 5U;
inline constexpr uint8_t H264_NAL_SPS = 7U;
inline constexpr uint8_t H264_NAL_PPS = 8U;
inline constexpr uint8_t H264_NAL_FILLER = 12U;

inline constexpr uint8_t HEVC_NAL_VPS = 32U;
inline constexpr uint8_t HEVC_NAL_SPS = 33U;
inline constexpr uint8_t HEVC_NAL_PPS = 34U;
inline constexpr uint8_t HEVC_NAL_FILLER = 38U;

struct AnnexBNalSlice {
    size_t startCodeOffset = 0U;
    size_t payloadOffset = 0U;
    size_t payloadSize = 0U;
};

struct H264SpsInfo {
    uint8_t profileIdc = 0U;
    uint8_t constraintFlags = 0U;
    uint8_t levelIdc = 0U;
    uint32_t chromaFormatIdc = 1U;
    uint32_t bitDepthLuma = 8U;
    uint32_t bitDepthChroma = 8U;
    uint32_t maxRefFrames = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    bool vuiPresent = false;
    bool bitstreamRestrictionPresent = false;
    uint32_t maxNumReorderFrames = 0U;
    uint32_t maxDecFrameBuffering = 0U;
};

struct HevcSpsInfo {
    uint8_t generalProfileSpace = 0U;
    bool generalTierFlag = false;
    uint8_t generalProfileIdc = 0U;
    uint32_t generalProfileCompatibilityFlags = 0U;
    uint64_t generalConstraintIndicatorFlags = 0ULL;
    uint8_t generalLevelIdc = 0U;
    uint8_t subLayersMinus1 = 0U;
    bool temporalIdNested = false;
    uint32_t chromaFormatIdc = 1U;
    uint32_t bitDepthLuma = 8U;
    uint32_t bitDepthChroma = 8U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t maxDecPicBufferingMinus1 = 0U;
    uint32_t maxNumReorderPics = 0U;
};

std::vector<AnnexBNalSlice> splitAnnexBNals(std::span<const uint8_t> data);
std::vector<uint8_t> annexBToRbsp(std::span<const uint8_t> nal);
std::vector<uint8_t> rbspToAnnexB(std::span<const uint8_t> rbsp);

bool inspectH264Sps(std::span<const uint8_t> spsNal, H264SpsInfo& outInfo);
std::optional<std::vector<uint8_t>> patchH264SpsLowLatency(std::span<const uint8_t> spsNal);

bool inspectHevcSps(std::span<const uint8_t> spsNal, HevcSpsInfo& outInfo);
std::optional<std::vector<uint8_t>> patchHevcSpsLowLatency(std::span<const uint8_t> spsNal);

// Converts a length-prefixed AVCC/HVCC sample buffer into an Annex B access unit
// inside `out` (reusing its capacity). Strips filler NALUs (H.264 type 12, HEVC
// type 38). When `isKeyframe` is true, prepends `parameterSets` ahead of the
// slices and ensures every SPS states no frame reordering.
bool convertLengthPrefixedToAnnexB(VideoCodec codec, std::span<const uint8_t> sampleData,
                                   uint32_t nalLengthSize,
                                   std::span<const std::span<const uint8_t>> parameterSets,
                                   bool isKeyframe, std::vector<uint8_t>& out);

// Verifies that `accessUnit` is a well-formed Annex B access unit for `codec`:
// non-empty, starts with a start code, contains at least one VCL picture NALU,
// and when `expectKeyframe` is true carries parameter sets ahead of an IDR/IRAP
// slice with SPS headers declaring no reordering.
bool isValidAnnexBAccessUnit(VideoCodec codec, std::span<const uint8_t> accessUnit,
                             bool expectKeyframe) noexcept;

} // namespace satellite::screen
