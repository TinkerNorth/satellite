// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_bitstream.h"

#include "core/bits.h"
#include "core/screen/bitstream_vui_internal.h"
#include "core/screen/stream_headers.h"

#include <cstddef>
#include <cstdint>

namespace satellite::screen {

namespace {

bool isSpsNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    if (codec == VideoCodec::H264) return detail::h264NalType(nal) == H264_NAL_SPS;
    if (codec == VideoCodec::Hevc) return detail::hevcNalType(nal) == HEVC_NAL_SPS;
    return false;
}

bool isVclNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    if (codec == VideoCodec::H264) {
        const uint8_t t = detail::h264NalType(nal);
        return t >= H264_NAL_SLICE_NON_IDR && t <= H264_NAL_SLICE_IDR;
    }
    if (codec == VideoCodec::Hevc) return nal.size() >= 2U && detail::hevcNalType(nal) < 32U;
    return false;
}

bool isIrapNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    if (codec == VideoCodec::H264) return detail::h264NalType(nal) == H264_NAL_SLICE_IDR;
    if (codec == VideoCodec::Hevc) {
        const uint8_t t = detail::hevcNalType(nal);
        return nal.size() >= 2U && t >= 16U && t <= 21U;
    }
    return false;
}

std::optional<BitstreamFormat> lengthFormatFor(uint32_t nalLengthSize) noexcept {
    switch (nalLengthSize) {
    case 1U:
        return BitstreamFormat::LengthPrefixed1;
    case 2U:
        return BitstreamFormat::LengthPrefixed2;
    case 4U:
        return BitstreamFormat::LengthPrefixed4;
    default:
        return std::nullopt;
    }
}

} // namespace

bool convertLengthPrefixedToAnnexB(VideoCodec codec, std::span<const uint8_t> sampleData,
                                   uint32_t nalLengthSize,
                                   std::span<const std::span<const uint8_t>> parameterSets,
                                   bool isKeyframe, std::vector<uint8_t>& out,
                                   ColorProfile colorProfile,
                                   std::optional<Hdr10MasteringMetadata> hdr10Metadata) {
    out.clear();
    const std::optional<BitstreamFormat> format = lengthFormatFor(nalLengthSize);
    if (!format || sampleData.empty()) return false;

    size_t offset = 0U;
    bool hasSlice = false;
    while (offset < sampleData.size()) {
        if (sampleData.size() - offset < nalLengthSize) return false;
        uint32_t nalLen = 0U;
        for (uint32_t i = 0U; i < nalLengthSize; ++i) {
            nalLen = (nalLen << 8U) | bits::u32(sampleData[offset + i]);
        }
        offset += nalLengthSize;
        if (nalLen == 0U || nalLen > sampleData.size() - offset) return false;
        const std::span<const uint8_t> nal = sampleData.subspan(offset, nalLen);
        offset += nalLen;
        if (!isAudOrFiller(codec, nal) && isVclNal(codec, nal)) hasSlice = true;
    }
    if (!hasSlice) return false;

    NormalizeOptions opts{};
    opts.codec = codec;
    opts.inputFormat = *format;
    opts.stripAudAndFiller = true;
    opts.patchSps = true;
    opts.colorProfile = colorProfile;
    opts.hdr10Metadata = isKeyframe ? hdr10Metadata : std::nullopt;
    if (isKeyframe) opts.prependNals = parameterSets;
    return normalizeAccessUnit(sampleData, opts, out);
}

bool isValidAnnexBAccessUnit(VideoCodec codec, std::span<const uint8_t> accessUnit,
                             bool expectKeyframe) noexcept {
    if (accessUnit.size() < 4U || detail::startCodeLengthAt(accessUnit, 0U) == 0U) return false;

    size_t pos = 0U;
    bool hasVcl = false;
    bool hasIrap = false;
    bool hasSpsBeforeVcl = false;
    while (pos < accessUnit.size()) {
        const size_t scLen = detail::startCodeLengthAt(accessUnit, pos);
        if (scLen == 0U) return false;
        const size_t payloadStart = pos + scLen;
        size_t nextPos = payloadStart;
        while (nextPos < accessUnit.size() &&
               detail::startCodeLengthAt(accessUnit, nextPos) == 0U) {
            ++nextPos;
        }
        if (nextPos == payloadStart) return false;
        const std::span<const uint8_t> nal =
            accessUnit.subspan(payloadStart, nextPos - payloadStart);
        if (isSpsNal(codec, nal) && !hasVcl) hasSpsBeforeVcl = true;
        if (isVclNal(codec, nal)) hasVcl = true;
        if (isIrapNal(codec, nal)) hasIrap = true;
        pos = nextPos;
    }
    if (!hasVcl) return false;
    if (!expectKeyframe) return true;
    return hasSpsBeforeVcl && hasIrap && whatReordering(codec, accessUnit) == Reordering::SaysNone;
}

} // namespace satellite::screen
