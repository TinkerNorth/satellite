// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Annex B bitstream normalizer and SPS/VUI patcher shared across all OS and GPU
// picture adapters (VideoToolbox, Media Foundation, NVENC, AMF, QSV, VAAPI, Vulkan).
// Converts AVCC/HVCC length-prefixed access units to Annex B, strips AUD and filler
// NAL units so still-picture repeats stay tiny, rewrites H.264 SPS VUI for BT.709
// limited range and zero frame reordering, and verifies/patches HEVC SPS reorder
// counts so every hardware encoder passes whatReordering() == Reordering::SaysNone.
#pragma once

#include "core/screen/stream_params.h"
#include "core/screen/win_color_math.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen {

inline constexpr uint8_t H264_NAL_SPS = 7U;
inline constexpr uint8_t H264_NAL_PPS = 8U;
inline constexpr uint8_t H264_NAL_AUD = 9U;
inline constexpr uint8_t H264_NAL_FILLER = 12U;

inline constexpr uint8_t HEVC_NAL_VPS = 32U;
inline constexpr uint8_t HEVC_NAL_SPS = 33U;
inline constexpr uint8_t HEVC_NAL_PPS = 34U;
inline constexpr uint8_t HEVC_NAL_AUD = 35U;
inline constexpr uint8_t HEVC_NAL_FILLER = 38U;
inline constexpr uint8_t HEVC_NAL_PREFIX_SEI = 39U;

inline constexpr uint8_t HEVC_SEI_MASTERING_DISPLAY = 137U;
inline constexpr uint8_t HEVC_SEI_CONTENT_LIGHT_LEVEL = 144U;

inline constexpr uint8_t VUI_VIDEO_FORMAT_UNSPECIFIED = 5U;
inline constexpr uint8_t VUI_COLOUR_BT709 = 1U;
inline constexpr uint8_t VUI_COLOUR_BT2020_PRIMARIES = 9U;
inline constexpr uint8_t VUI_TRANSFER_PQ_ST2084 = 16U;
inline constexpr uint8_t VUI_MATRIX_BT2020_NCL = 9U;

inline constexpr uint8_t AV1_OBU_METADATA = 5U;
inline constexpr uint8_t AV1_METADATA_TYPE_HDR_CLL = 1U;
inline constexpr uint8_t AV1_METADATA_TYPE_HDR_MDCV = 2U;

enum class ColorProfile : uint8_t {
    SdrBt709Limited = 0,
    Hdr10PqBt2020Limited = 1,
};

struct Av1ColorConfig {
    uint8_t colorPrimaries = VUI_COLOUR_BT709;
    uint8_t transferCharacteristics = VUI_COLOUR_BT709;
    uint8_t matrixCoefficients = VUI_COLOUR_BT709;
    bool colorRangeFull = false;
    uint8_t bitDepth = 8U;
    bool operator==(const Av1ColorConfig&) const = default;
};

struct NalSlice {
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
    bool videoSignalTypePresent = false;
    uint8_t videoFormat = VUI_VIDEO_FORMAT_UNSPECIFIED;
    bool videoFullRange = false;
    bool colourDescriptionPresent = false;
    uint8_t colourPrimaries = 0U;
    uint8_t transferCharacteristics = 0U;
    uint8_t matrixCoefficients = 0U;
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
    bool allLayersZeroReorder = false;
    bool vuiPresent = false;
    bool videoSignalTypePresent = false;
    uint8_t videoFormat = VUI_VIDEO_FORMAT_UNSPECIFIED;
    bool videoFullRange = false;
    bool colourDescriptionPresent = false;
    uint8_t colourPrimaries = 0U;
    uint8_t transferCharacteristics = 0U;
    uint8_t matrixCoefficients = 0U;
};

struct H264ParameterSets {
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

struct HevcParameterSets {
    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

enum class BitstreamFormat : uint8_t {
    AnnexB,
    LengthPrefixed1,
    LengthPrefixed2,
    LengthPrefixed4,
};

struct NormalizeOptions {
    VideoCodec codec = VideoCodec::H264;
    BitstreamFormat inputFormat = BitstreamFormat::AnnexB;
    bool stripAudAndFiller = true;
    bool patchSps = true;
    ColorProfile colorProfile = ColorProfile::SdrBt709Limited;
    // Optional HDR10 SEI metadata injected right after an HEVC SPS when
    // colorProfile == Hdr10PqBt2020Limited.
    std::optional<Hdr10MasteringMetadata> hdr10Metadata{};
    // Optional out-of-band NAL units (without start codes) emitted in front of the
    // access unit (for encoders that supply SPS/PPS/VPS out-of-band).
    std::span<const std::span<const uint8_t>> prependNals{};
};

std::vector<NalSlice> splitAnnexBNals(std::span<const uint8_t> data);

// Splits an AVCC/HVCC length-prefixed buffer with 1-, 2-, or 4-byte big-endian
// lengths into NAL slices. Returns false and clears `out` if truncated or invalid.
bool splitLengthPrefixedNals(std::span<const uint8_t> data, size_t lengthBytes,
                             std::vector<NalSlice>& out);

std::vector<uint8_t> nalToRbsp(std::span<const uint8_t> nal);
std::vector<uint8_t> rbspToNal(std::span<const uint8_t> rbsp);

// True for H.264 AUD (9) / Filler (12) and HEVC AUD (35) / Filler (38).
bool isAudOrFiller(VideoCodec codec, std::span<const uint8_t> nal) noexcept;

bool inspectH264Sps(std::span<const uint8_t> spsNal, H264SpsInfo& out);

// Rewrites an H.264 SPS NAL (without start code) to guarantee:
//   - video_signal_type_present_flag=1, video_full_range_flag=0 (limited range),
//     colour_description_present_flag=1, BT.709 (1 / 1 / 1);
//   - bitstream_restriction_flag=1, max_num_reorder_frames=0,
//     max_dec_frame_buffering <= max_num_ref_frames.
// Returns std::nullopt if `spsNal` is not a valid H.264 SPS.
std::optional<std::vector<uint8_t>> patchH264SpsLowLatency(std::span<const uint8_t> spsNal);

bool inspectHevcSps(std::span<const uint8_t> spsNal, HevcSpsInfo& out);

// Rewrites a base-layer HEVC SPS NAL (without start code) so every temporal sub-layer
// declares sps_max_num_reorder_pics=0 and sps_max_latency_increase_plus1=0 while
// keeping each layer's sps_max_dec_pic_buffering_minus1 intact. When `profile` is
// Hdr10PqBt2020Limited (or when VUI syntax is present), rewrites the VUI color
// description to match `profile` (BT.709 limited or BT.2020 PQ limited).
std::optional<std::vector<uint8_t>>
patchHevcSpsLowLatency(std::span<const uint8_t> spsNal,
                       ColorProfile profile = ColorProfile::SdrBt709Limited);

// Builds an HEVC PREFIX_SEI_NUT (type 39) containing Mastering Display Colour
// Volume (SEI 137) and Content Light Level Info (SEI 144), escaped to NAL bytes
// without an Annex-B start code.
std::vector<uint8_t> buildHevcHdr10SeiNal(const Hdr10MasteringMetadata& meta);

// Returns the ITU-T H.273 / AV1 color_config values for `profile`.
Av1ColorConfig av1ColorConfigFor(ColorProfile profile) noexcept;

// Builds two length-delimited AV1 OBU_METADATA OBUs carrying HDR_MDCV (type 2)
// and HDR_CLL (type 1) per AV1 specification §6.7.
std::vector<uint8_t> buildAv1Hdr10MetadataObus(const Hdr10MasteringMetadata& meta);

bool extractH264SpsPps(std::span<const uint8_t> annexB, H264ParameterSets& out);
bool extractHevcVpsSpsPps(std::span<const uint8_t> annexB, HevcParameterSets& out);

// Appends a 4-byte Annex B start code (00 00 00 01) followed by `nal` to `out`.
void appendAnnexBNal(std::span<const uint8_t> nal, std::vector<uint8_t>& out);

// Normalizes one access unit into Annex B in `out` (clearing `out` first and reusing
// its capacity). On keyframes, prepends `options.prependNals` (when non-empty),
// strips AUD/filler NALUs when requested, and patches every base-layer SPS when
// requested. Returns false and clears `out` if a length-prefixed input is truncated.
bool normalizeAccessUnit(std::span<const uint8_t> input, const NormalizeOptions& options,
                         std::vector<uint8_t>& out);

} // namespace satellite::screen
