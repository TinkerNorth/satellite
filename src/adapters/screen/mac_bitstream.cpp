// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_bitstream.h"

#include "core/bits.h"
#include "core/screen/stream_headers.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen {

namespace {

size_t startCodeLengthAt(std::span<const uint8_t> data, size_t offset) noexcept {
    if (offset + 3U <= data.size() && data[offset] == 0x00U && data[offset + 1U] == 0x00U) {
        if (data[offset + 2U] == 0x01U) return 3U;
        if (offset + 4U <= data.size() && data[offset + 2U] == 0x00U &&
            data[offset + 3U] == 0x01U) {
            return 4U;
        }
    }
    return 0U;
}

uint8_t h264NalType(std::span<const uint8_t> nal) noexcept {
    return nal.empty() ? 0U : bits::lowByte(bits::u32(nal[0]) & 0x1FU);
}

uint8_t hevcNalType(std::span<const uint8_t> nal) noexcept {
    return nal.size() < 2U ? 0U : bits::lowByte((bits::u32(nal[0]) >> 1U) & 0x3FU);
}

bool isFillerNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return h264NalType(nal) == H264_NAL_FILLER;
    case VideoCodec::Hevc:
        return hevcNalType(nal) == HEVC_NAL_FILLER;
    case VideoCodec::Av1:
    case VideoCodec::PyroWave:
        return false;
    }
    return false;
}

bool isSpsNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return h264NalType(nal) == H264_NAL_SPS;
    case VideoCodec::Hevc:
        return hevcNalType(nal) == HEVC_NAL_SPS;
    case VideoCodec::Av1:
    case VideoCodec::PyroWave:
        return false;
    }
    return false;
}

bool isVclNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    switch (codec) {
    case VideoCodec::H264: {
        const uint8_t t = h264NalType(nal);
        return t >= H264_NAL_SLICE_NON_IDR && t <= H264_NAL_SLICE_IDR;
    }
    case VideoCodec::Hevc:
        return nal.size() >= 2U && hevcNalType(nal) < 32U;
    case VideoCodec::Av1:
    case VideoCodec::PyroWave:
        return false;
    }
    return false;
}

bool isIrapNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return h264NalType(nal) == H264_NAL_SLICE_IDR;
    case VideoCodec::Hevc: {
        const uint8_t t = hevcNalType(nal);
        return nal.size() >= 2U && t >= 16U && t <= 21U;
    }
    case VideoCodec::Av1:
    case VideoCodec::PyroWave:
        return false;
    }
    return false;
}

void appendParamOrPatchedSps(VideoCodec codec, std::span<const uint8_t> nal,
                             ColorProfile colorProfile,
                             const std::optional<Hdr10MasteringMetadata>& hdr10Metadata,
                             bool& emittedHdr10Sei, std::vector<uint8_t>& out) {
    if (isSpsNal(codec, nal)) {
        const std::optional<std::vector<uint8_t>> patched =
            (codec == VideoCodec::H264) ? patchH264SpsLowLatency(nal)
                                        : patchHevcSpsLowLatency(nal, colorProfile);
        if (patched) {
            appendAnnexBNal(*patched, out);
        } else {
            appendAnnexBNal(nal, out);
        }
        if (codec == VideoCodec::Hevc && colorProfile == ColorProfile::Hdr10PqBt2020Limited &&
            hdr10Metadata.has_value() && !emittedHdr10Sei) {
            const std::vector<uint8_t> sei = buildHevcHdr10SeiNal(*hdr10Metadata);
            if (!sei.empty()) {
                appendAnnexBNal(sei, out);
                emittedHdr10Sei = true;
            }
        }
        return;
    }
    appendAnnexBNal(nal, out);
}

std::optional<uint32_t> readBigEndianLength(std::span<const uint8_t> data, size_t offset,
                                            uint32_t lengthSize) noexcept {
    if (offset + lengthSize > data.size()) return std::nullopt;
    switch (lengthSize) {
    case 1U:
        return bits::u32(data[offset]);
    case 2U:
        return bits::u32(bits::loadBe16(data.data() + offset));
    case 4U:
        return bits::loadBe32(data.data() + offset);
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
    if (nalLengthSize != 1U && nalLengthSize != 2U && nalLengthSize != 4U) return false;
    if (sampleData.empty()) return false;

    bool emittedHdr10Sei = false;
    if (isKeyframe) {
        for (const std::span<const uint8_t> param : parameterSets) {
            if (!param.empty()) {
                appendParamOrPatchedSps(codec, param, colorProfile, hdr10Metadata, emittedHdr10Sei,
                                        out);
            }
        }
    }

    size_t offset = 0U;
    bool hasSlice = false;
    while (offset < sampleData.size()) {
        const std::optional<uint32_t> nalLen =
            readBigEndianLength(sampleData, offset, nalLengthSize);
        if (!nalLen) {
            out.clear();
            return false;
        }
        offset += nalLengthSize;
        if (*nalLen == 0U || offset + *nalLen > sampleData.size()) {
            out.clear();
            return false;
        }
        const std::span<const uint8_t> nal = sampleData.subspan(offset, *nalLen);
        offset += *nalLen;
        if (isFillerNal(codec, nal)) continue;
        if (isVclNal(codec, nal)) hasSlice = true;
        appendParamOrPatchedSps(codec, nal, colorProfile,
                                isKeyframe ? hdr10Metadata
                                           : std::optional<Hdr10MasteringMetadata>{},
                                emittedHdr10Sei, out);
    }
    if (!hasSlice) {
        out.clear();
        return false;
    }
    return true;
}

bool isValidAnnexBAccessUnit(VideoCodec codec, std::span<const uint8_t> accessUnit,
                             bool expectKeyframe) noexcept {
    if (accessUnit.size() < 4U || startCodeLengthAt(accessUnit, 0U) == 0U) return false;

    size_t pos = 0U;
    bool hasVcl = false;
    bool hasIrap = false;
    bool hasSpsBeforeVcl = false;
    while (pos < accessUnit.size()) {
        const size_t scLen = startCodeLengthAt(accessUnit, pos);
        if (scLen == 0U) return false;
        const size_t payloadStart = pos + scLen;
        size_t nextPos = payloadStart;
        while (nextPos < accessUnit.size() && startCodeLengthAt(accessUnit, nextPos) == 0U) {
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
