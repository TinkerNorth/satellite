// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/bitstream_vui.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace satellite::screen {

namespace {

constexpr uint32_t MAX_EXP_GOLOMB_ZEROS = 31U;
constexpr uint32_t H264_EXTENDED_SAR = 255U;
constexpr uint32_t H264_DEFAULT_LOG2_MAX_MV_LEN = 16U;
constexpr uint32_t MAX_HEVC_SUB_LAYERS_MINUS1 = 6U;
constexpr uint32_t MAX_CPB_CNT = 32U;
constexpr uint32_t MAX_POC_CYCLE = 255U;
constexpr uint32_t MAX_H264_BIT_DEPTH_MINUS8 = 6U;
constexpr uint32_t MAX_HEVC_BIT_DEPTH_MINUS8 = 8U;
constexpr std::array<uint8_t, 4> ANNEX_B_START_CODE = {0x00U, 0x00U, 0x00U, 0x01U};

class BitReader {
  public:
    explicit BitReader(std::span<const uint8_t> data) noexcept
        : data_(data), totalBits_(data.size() * 8U) {}

    bool bitAt(size_t index) const noexcept {
        if (index >= totalBits_) return false;
        const uint32_t byteVal = bits::u32(data_[index >> 3U]);
        const auto bitOffset = static_cast<uint32_t>(7U - (index & 7U));
        return bits::anySet(byteVal, 1U << bitOffset);
    }

    uint32_t readBits(uint32_t count) noexcept {
        if (count == 0U) return 0U;
        if (error_ || count > 32U || bitPos_ + count > totalBits_) {
            error_ = true;
            return 0U;
        }
        uint32_t out = 0U;
        for (uint32_t i = 0U; i < count; ++i) {
            out = (out << 1U) | (bitAt(bitPos_) ? 1U : 0U);
            ++bitPos_;
        }
        return out;
    }

    bool readFlag() noexcept { return readBits(1U) != 0U; }

    uint32_t readUe() noexcept {
        uint32_t leadingZeros = 0U;
        while (!error_) {
            if (bitPos_ >= totalBits_) {
                error_ = true;
                return 0U;
            }
            const bool bit = bitAt(bitPos_);
            ++bitPos_;
            if (bit) break;
            ++leadingZeros;
            if (leadingZeros > MAX_EXP_GOLOMB_ZEROS) {
                error_ = true;
                return 0U;
            }
        }
        if (error_ || leadingZeros == 0U) return 0U;
        const uint32_t suffix = readBits(leadingZeros);
        if (error_) return 0U;
        const uint64_t codeNum = ((1ULL << leadingZeros) - 1ULL) + bits::u64(suffix);
        if (codeNum > UINT32_MAX) {
            error_ = true;
            return 0U;
        }
        return static_cast<uint32_t>(codeNum);
    }

    int32_t readSe() noexcept {
        const uint32_t codeNum = readUe();
        if (error_ || codeNum == 0U) return 0;
        const uint64_t magnitude = (bits::u64(codeNum) + 1ULL) >> 1U;
        if (bits::anySet(codeNum, 1U)) {
            if (magnitude > 0x7FFFFFFFULL) {
                error_ = true;
                return 0;
            }
            return static_cast<int32_t>(magnitude);
        }
        if (magnitude > 0x80000000ULL) {
            error_ = true;
            return 0;
        }
        return static_cast<int32_t>(-static_cast<int64_t>(magnitude));
    }

    void skipBits(uint32_t count) noexcept {
        if (error_ || bitPos_ + count > totalBits_) {
            error_ = true;
            return;
        }
        bitPos_ += count;
    }

    void skipUe() noexcept { (void)readUe(); }
    void skipSe() noexcept { (void)readSe(); }

    bool ok() const noexcept { return !error_; }
    size_t bitPos() const noexcept { return bitPos_; }

  private:
    std::span<const uint8_t> data_;
    size_t totalBits_ = 0U;
    size_t bitPos_ = 0U;
    bool error_ = false;
};

class BitWriter {
  public:
    void writeBit(bool bit) {
        const auto bitInByte = static_cast<uint32_t>(bitCount_ & 7U);
        if (bitInByte == 0U) bytes_.push_back(0U);
        if (bit) {
            const uint32_t updated = bits::u32(bytes_.back()) | (1U << (7U - bitInByte));
            bytes_.back() = bits::lowByte(updated);
        }
        ++bitCount_;
    }

    void writeBits(uint32_t value, uint32_t count) {
        if (count > 32U) return;
        for (uint32_t i = count; i > 0U; --i) { writeBit(bits::anySet(value, 1U << (i - 1U))); }
    }

    void writeFlag(bool value) { writeBit(value); }

    void writeUe(uint32_t value) {
        const uint64_t codeNum = bits::u64(value) + 1ULL;
        const auto bitLen = static_cast<uint32_t>(std::bit_width(codeNum));
        const uint32_t leadingZeros = bitLen - 1U;
        for (uint32_t i = 0U; i < leadingZeros; ++i) writeBit(false);
        for (uint32_t i = bitLen; i > 0U; --i) { writeBit(((codeNum >> (i - 1U)) & 1ULL) != 0ULL); }
    }

    void writeRbspTrailingBits() {
        writeBit(true);
        while ((bitCount_ & 7U) != 0U) writeBit(false);
    }

    void copyRangeFrom(const BitReader& reader, size_t startBit, size_t bitCount) {
        for (size_t i = 0U; i < bitCount; ++i) writeBit(reader.bitAt(startBit + i));
    }

    const std::vector<uint8_t>& bytes() const noexcept { return bytes_; }

  private:
    std::vector<uint8_t> bytes_;
    size_t bitCount_ = 0U;
};

bool isStartCode3(std::span<const uint8_t> data, size_t pos) noexcept {
    return pos + 2U < data.size() && data[pos] == 0x00U && data[pos + 1U] == 0x00U &&
           data[pos + 2U] == 0x01U;
}

bool isStartCode4(std::span<const uint8_t> data, size_t pos) noexcept {
    return pos + 3U < data.size() && data[pos] == 0x00U && data[pos + 1U] == 0x00U &&
           data[pos + 2U] == 0x00U && data[pos + 3U] == 0x01U;
}

size_t startCodeLengthAt(std::span<const uint8_t> data, size_t pos) noexcept {
    if (isStartCode4(data, pos)) return 4U;
    if (isStartCode3(data, pos)) return 3U;
    return 0U;
}

bool isH264HighProfile(uint8_t profileIdc) noexcept {
    switch (profileIdc) {
    case 44U:
    case 83U:
    case 86U:
    case 100U:
    case 110U:
    case 118U:
    case 122U:
    case 128U:
    case 134U:
    case 135U:
    case 138U:
    case 139U:
    case 244U:
        return true;
    default:
        return false;
    }
}

bool skipH264ScalingList(BitReader& reader, uint32_t listSize) noexcept {
    int64_t lastScale = 8;
    int64_t nextScale = 8;
    for (uint32_t j = 0U; j < listSize; ++j) {
        if (nextScale != 0) {
            const int64_t deltaScale = reader.readSe();
            if (!reader.ok() || deltaScale < -128 || deltaScale > 127) return false;
            nextScale = (lastScale + deltaScale + 256) % 256;
        }
        lastScale = (nextScale == 0) ? lastScale : nextScale;
    }
    return reader.ok();
}

bool skipH264HrdParameters(BitReader& reader) noexcept {
    const uint32_t cpbCntMinus1 = reader.readUe();
    if (!reader.ok() || cpbCntMinus1 >= MAX_CPB_CNT) return false;
    reader.skipBits(8U);
    for (uint32_t i = 0U; i <= cpbCntMinus1; ++i) {
        reader.skipUe();
        reader.skipUe();
        reader.skipBits(1U);
        if (!reader.ok()) return false;
    }
    reader.skipBits(20U);
    return reader.ok();
}

std::optional<size_t> findRbspStopBitPos(std::span<const uint8_t> rbsp) noexcept {
    size_t endByte = rbsp.size();
    while (endByte > 0U && rbsp[endByte - 1U] == 0x00U) --endByte;
    if (endByte == 0U) return std::nullopt;
    const uint8_t lastByte = rbsp[endByte - 1U];
    const auto trailingZeros = static_cast<uint32_t>(std::countr_zero(lastByte));
    return (endByte - 1U) * 8U + (7U - trailingZeros);
}

struct H264SpsParseState {
    H264SpsInfo info;
    size_t vuiFlagBitPos = 0U;
    size_t videoSignalTypeBitPos = 0U;
    size_t videoSignalTypeEndBitPos = 0U;
    size_t restrictionFlagBitPos = 0U;
    bool mvOverPicBoundaries = true;
    uint32_t maxBytesPerPicDenom = 0U;
    uint32_t maxBitsPerMbDenom = 0U;
    uint32_t log2MaxMvLengthH = H264_DEFAULT_LOG2_MAX_MV_LEN;
    uint32_t log2MaxMvLengthV = H264_DEFAULT_LOG2_MAX_MV_LEN;
};

bool parseH264SpsPreVui(BitReader& reader, H264SpsParseState& state) noexcept {
    state.info.profileIdc = bits::lowByte(reader.readBits(8U));
    state.info.constraintFlags = bits::lowByte(reader.readBits(8U));
    state.info.levelIdc = bits::lowByte(reader.readBits(8U));
    const uint32_t spsId = reader.readUe();
    if (!reader.ok() || spsId > 31U) return false;

    bool separateColourPlane = false;
    if (isH264HighProfile(state.info.profileIdc)) {
        state.info.chromaFormatIdc = reader.readUe();
        if (!reader.ok() || state.info.chromaFormatIdc > 3U) return false;
        if (state.info.chromaFormatIdc == 3U) separateColourPlane = reader.readFlag();
        const uint32_t lumaMinus8 = reader.readUe();
        const uint32_t chromaMinus8 = reader.readUe();
        if (!reader.ok() || lumaMinus8 > MAX_H264_BIT_DEPTH_MINUS8 ||
            chromaMinus8 > MAX_H264_BIT_DEPTH_MINUS8) {
            return false;
        }
        state.info.bitDepthLuma = 8U + lumaMinus8;
        state.info.bitDepthChroma = 8U + chromaMinus8;
        reader.skipBits(1U);
        const bool scalingMatrixPresent = reader.readFlag();
        if (!reader.ok()) return false;
        if (scalingMatrixPresent) {
            const uint32_t listCount = (state.info.chromaFormatIdc != 3U) ? 8U : 12U;
            for (uint32_t i = 0U; i < listCount; ++i) {
                if (reader.readFlag() && !skipH264ScalingList(reader, (i < 6U) ? 16U : 64U)) {
                    return false;
                }
                if (!reader.ok()) return false;
            }
        }
    }

    const uint32_t log2MaxFrameNum = reader.readUe();
    const uint32_t pocType = reader.readUe();
    if (!reader.ok() || log2MaxFrameNum > 12U || pocType > 2U) return false;

    if (pocType == 0U) {
        const uint32_t log2MaxPoc = reader.readUe();
        if (!reader.ok() || log2MaxPoc > 12U) return false;
    } else if (pocType == 1U) {
        reader.skipBits(1U);
        reader.skipSe();
        reader.skipSe();
        const uint32_t cycleLen = reader.readUe();
        if (!reader.ok() || cycleLen > MAX_POC_CYCLE) return false;
        for (uint32_t i = 0U; i < cycleLen; ++i) {
            reader.skipSe();
            if (!reader.ok()) return false;
        }
    }

    state.info.maxRefFrames = reader.readUe();
    reader.skipBits(1U);
    const uint32_t widthInMbsMinus1 = reader.readUe();
    const uint32_t heightInMapUnitsMinus1 = reader.readUe();
    const bool frameMbsOnly = reader.readFlag();
    if (!frameMbsOnly) reader.skipBits(1U);
    reader.skipBits(1U);

    uint32_t cropLeft = 0U;
    uint32_t cropRight = 0U;
    uint32_t cropTop = 0U;
    uint32_t cropBottom = 0U;
    if (reader.readFlag()) {
        cropLeft = reader.readUe();
        cropRight = reader.readUe();
        cropTop = reader.readUe();
        cropBottom = reader.readUe();
    }
    if (!reader.ok() || state.info.maxRefFrames > 16U) return false;

    const uint64_t codedW = (bits::u64(widthInMbsMinus1) + 1ULL) * 16ULL;
    const uint64_t fieldFactor = frameMbsOnly ? 1ULL : 2ULL;
    const uint64_t codedH = (bits::u64(heightInMapUnitsMinus1) + 1ULL) * 16ULL * fieldFactor;
    const bool monochrome = (state.info.chromaFormatIdc == 0U) || separateColourPlane;
    const uint64_t cropUnitX =
        monochrome ? 1ULL : ((state.info.chromaFormatIdc == 3U) ? 1ULL : 2ULL);
    const uint64_t cropUnitY =
        (monochrome ? 1ULL : ((state.info.chromaFormatIdc == 1U) ? 2ULL : 1ULL)) * fieldFactor;
    const uint64_t cropW = (bits::u64(cropLeft) + bits::u64(cropRight)) * cropUnitX;
    const uint64_t cropH = (bits::u64(cropTop) + bits::u64(cropBottom)) * cropUnitY;
    const uint64_t finalW = (codedW > cropW) ? (codedW - cropW) : codedW;
    const uint64_t finalH = (codedH > cropH) ? (codedH - cropH) : codedH;
    state.info.width = static_cast<uint32_t>(std::min<uint64_t>(finalW, UINT32_MAX));
    state.info.height = static_cast<uint32_t>(std::min<uint64_t>(finalH, UINT32_MAX));

    state.vuiFlagBitPos = reader.bitPos();
    state.info.vuiPresent = reader.readFlag();
    return reader.ok();
}

bool parseH264Vui(BitReader& reader, H264SpsParseState& state) noexcept {
    if (!state.info.vuiPresent) return true;

    if (reader.readFlag()) {
        const uint32_t aspectIdc = reader.readBits(8U);
        if (aspectIdc == H264_EXTENDED_SAR) reader.skipBits(32U);
    }
    if (reader.readFlag()) reader.skipBits(1U);
    if (!reader.ok()) return false;

    state.videoSignalTypeBitPos = reader.bitPos();
    state.info.videoSignalTypePresent = reader.readFlag();
    if (state.info.videoSignalTypePresent) {
        state.info.videoFormat = bits::lowByte(reader.readBits(3U));
        state.info.videoFullRange = reader.readFlag();
        state.info.colourDescriptionPresent = reader.readFlag();
        if (state.info.colourDescriptionPresent) {
            state.info.colourPrimaries = bits::lowByte(reader.readBits(8U));
            state.info.transferCharacteristics = bits::lowByte(reader.readBits(8U));
            state.info.matrixCoefficients = bits::lowByte(reader.readBits(8U));
        }
    }
    state.videoSignalTypeEndBitPos = reader.bitPos();
    if (!reader.ok()) return false;

    if (reader.readFlag()) {
        const uint32_t topLoc = reader.readUe();
        const uint32_t botLoc = reader.readUe();
        if (!reader.ok() || topLoc > 5U || botLoc > 5U) return false;
    }
    if (reader.readFlag()) reader.skipBits(65U);
    if (!reader.ok()) return false;

    const bool nalHrd = reader.readFlag();
    if (nalHrd && !skipH264HrdParameters(reader)) return false;
    const bool vclHrd = reader.readFlag();
    if (vclHrd && !skipH264HrdParameters(reader)) return false;
    if (nalHrd || vclHrd) reader.skipBits(1U);

    reader.skipBits(1U);
    state.restrictionFlagBitPos = reader.bitPos();
    state.info.bitstreamRestrictionPresent = reader.readFlag();
    if (!reader.ok()) return false;

    if (state.info.bitstreamRestrictionPresent) {
        state.mvOverPicBoundaries = reader.readFlag();
        state.maxBytesPerPicDenom = reader.readUe();
        state.maxBitsPerMbDenom = reader.readUe();
        state.log2MaxMvLengthH = reader.readUe();
        state.log2MaxMvLengthV = reader.readUe();
        state.info.maxNumReorderFrames = reader.readUe();
        state.info.maxDecFrameBuffering = reader.readUe();
    }
    return reader.ok();
}

void writeBt709VideoSignalType(BitWriter& writer, uint8_t videoFormat) {
    writer.writeFlag(true); // video_signal_type_present_flag
    writer.writeBits(bits::u32(videoFormat) & 0x07U, 3U);
    writer.writeFlag(false); // video_full_range_flag = 0 (limited range)
    writer.writeFlag(true);  // colour_description_present_flag
    writer.writeBits(VUI_COLOUR_BT709, 8U);
    writer.writeBits(VUI_COLOUR_BT709, 8U);
    writer.writeBits(VUI_COLOUR_BT709, 8U);
}

struct HevcOrderingLayer {
    uint32_t maxDecPicBufferingMinus1 = 0U;
    uint32_t maxNumReorderPics = 0U;
    uint32_t maxLatencyIncreasePlus1 = 0U;
};

struct HevcSpsParseState {
    HevcSpsInfo info;
    size_t orderingStartBitPos = 0U;
    size_t orderingEndBitPos = 0U;
    std::array<HevcOrderingLayer, MAX_HEVC_SUB_LAYERS_MINUS1 + 1U> layers{};
    size_t layerCount = 0U;
};

bool isBaseLayerHevcSps(std::span<const uint8_t> nal) noexcept {
    if (nal.size() < 2U) return false;
    const uint32_t nalType = (bits::u32(nal[0]) >> 1U) & 0x3FU;
    const uint32_t layerHigh = bits::u32(nal[0]) & 1U;
    const uint32_t layerLow = bits::u32(nal[1]) >> 3U;
    const uint32_t temporalIdPlus1 = bits::u32(nal[1]) & 0x07U;
    return nalType == HEVC_NAL_SPS && layerHigh == 0U && layerLow == 0U && temporalIdPlus1 != 0U;
}

bool parseHevcProfileTierLevel(BitReader& reader, uint8_t maxSubLayersMinus1,
                               HevcSpsInfo& info) noexcept {
    info.generalProfileSpace = bits::lowByte(reader.readBits(2U));
    info.generalTierFlag = reader.readFlag();
    info.generalProfileIdc = bits::lowByte(reader.readBits(5U));
    info.generalProfileCompatibilityFlags = reader.readBits(32U);
    const uint64_t hi16 = bits::u64(reader.readBits(16U));
    const uint64_t lo32 = bits::u64(reader.readBits(32U));
    info.generalConstraintIndicatorFlags = (hi16 << 32U) | lo32;
    info.generalLevelIdc = bits::lowByte(reader.readBits(8U));
    if (!reader.ok()) return false;

    uint32_t subLayerProfileMask = 0U;
    uint32_t subLayerLevelMask = 0U;
    for (uint8_t i = 0U; i < maxSubLayersMinus1; ++i) {
        if (reader.readFlag()) subLayerProfileMask |= 1U << i;
        if (reader.readFlag()) subLayerLevelMask |= 1U << i;
    }
    if (maxSubLayersMinus1 > 0U) {
        for (uint8_t i = maxSubLayersMinus1; i < 8U; ++i) reader.skipBits(2U);
    }
    for (uint8_t i = 0U; i < maxSubLayersMinus1; ++i) {
        if (bits::anySet(subLayerProfileMask, 1U << i)) reader.skipBits(88U);
        if (bits::anySet(subLayerLevelMask, 1U << i)) reader.skipBits(8U);
    }
    return reader.ok();
}

bool parseHevcSpsPrefix(BitReader& reader, HevcSpsParseState& state) noexcept {
    reader.skipBits(4U);
    state.info.subLayersMinus1 = bits::lowByte(reader.readBits(3U));
    state.info.temporalIdNested = reader.readFlag();
    if (!reader.ok() || state.info.subLayersMinus1 > MAX_HEVC_SUB_LAYERS_MINUS1) return false;

    if (!parseHevcProfileTierLevel(reader, state.info.subLayersMinus1, state.info)) return false;

    const uint32_t spsId = reader.readUe();
    state.info.chromaFormatIdc = reader.readUe();
    if (!reader.ok() || spsId > 15U || state.info.chromaFormatIdc > 3U) return false;
    bool separateColourPlane = false;
    if (state.info.chromaFormatIdc == 3U) separateColourPlane = reader.readFlag();

    const uint32_t codedW = reader.readUe();
    const uint32_t codedH = reader.readUe();
    uint32_t cropLeft = 0U;
    uint32_t cropRight = 0U;
    uint32_t cropTop = 0U;
    uint32_t cropBottom = 0U;
    if (reader.readFlag()) {
        cropLeft = reader.readUe();
        cropRight = reader.readUe();
        cropTop = reader.readUe();
        cropBottom = reader.readUe();
    }

    const uint32_t lumaMinus8 = reader.readUe();
    const uint32_t chromaMinus8 = reader.readUe();
    const uint32_t log2MaxPoc = reader.readUe();
    const bool subLayerOrderingPresent = reader.readFlag();
    if (!reader.ok() || lumaMinus8 > MAX_HEVC_BIT_DEPTH_MINUS8 ||
        chromaMinus8 > MAX_HEVC_BIT_DEPTH_MINUS8 || log2MaxPoc > 12U) {
        return false;
    }
    state.info.bitDepthLuma = 8U + lumaMinus8;
    state.info.bitDepthChroma = 8U + chromaMinus8;

    const bool monochrome = (state.info.chromaFormatIdc == 0U) || separateColourPlane;
    const uint64_t subWidthC =
        monochrome ? 1ULL : ((state.info.chromaFormatIdc == 3U) ? 1ULL : 2ULL);
    const uint64_t subHeightC =
        monochrome ? 1ULL : ((state.info.chromaFormatIdc == 1U) ? 2ULL : 1ULL);
    const uint64_t cropW = (bits::u64(cropLeft) + bits::u64(cropRight)) * subWidthC;
    const uint64_t cropH = (bits::u64(cropTop) + bits::u64(cropBottom)) * subHeightC;
    const uint64_t finalW = (bits::u64(codedW) > cropW) ? (bits::u64(codedW) - cropW) : codedW;
    const uint64_t finalH = (bits::u64(codedH) > cropH) ? (bits::u64(codedH) - cropH) : codedH;
    state.info.width = static_cast<uint32_t>(std::min<uint64_t>(finalW, UINT32_MAX));
    state.info.height = static_cast<uint32_t>(std::min<uint64_t>(finalH, UINT32_MAX));

    state.orderingStartBitPos = reader.bitPos();
    const uint8_t firstLayer = subLayerOrderingPresent ? 0U : state.info.subLayersMinus1;
    state.layerCount = 0U;
    bool allZero = true;
    for (uint8_t i = firstLayer; i <= state.info.subLayersMinus1; ++i) {
        HevcOrderingLayer layer{};
        layer.maxDecPicBufferingMinus1 = reader.readUe();
        layer.maxNumReorderPics = reader.readUe();
        layer.maxLatencyIncreasePlus1 = reader.readUe();
        if (!reader.ok()) return false;
        if (layer.maxNumReorderPics != 0U) allZero = false;
        state.layers[state.layerCount++] = layer;
    }
    state.orderingEndBitPos = reader.bitPos();

    if (state.layerCount > 0U) {
        const HevcOrderingLayer& highest = state.layers[state.layerCount - 1U];
        state.info.maxDecPicBufferingMinus1 = highest.maxDecPicBufferingMinus1;
        state.info.maxNumReorderPics = highest.maxNumReorderPics;
        state.info.allLayersZeroReorder = allZero;
    }
    return true;
}

void emitNormalizedNal(std::span<const uint8_t> nal, const NormalizeOptions& options,
                       std::vector<uint8_t>& out) {
    if (nal.empty()) return;
    if (options.stripAudAndFiller && isAudOrFiller(options.codec, nal)) return;
    if (options.patchSps) {
        if (options.codec == VideoCodec::H264 && (bits::u32(nal[0]) & 0x1FU) == H264_NAL_SPS) {
            if (const auto patched = patchH264SpsLowLatency(nal)) {
                appendAnnexBNal(*patched, out);
                return;
            }
        } else if (options.codec == VideoCodec::Hevc && isBaseLayerHevcSps(nal)) {
            if (const auto patched = patchHevcSpsLowLatency(nal)) {
                appendAnnexBNal(*patched, out);
                return;
            }
        }
    }
    appendAnnexBNal(nal, out);
}

} // namespace

std::vector<NalSlice> splitAnnexBNals(std::span<const uint8_t> data) {
    std::vector<NalSlice> slices;
    if (data.size() < 3U) return slices;

    size_t pos = 0U;
    while (pos < data.size()) {
        const size_t scLen = startCodeLengthAt(data, pos);
        if (scLen == 0U) {
            ++pos;
            continue;
        }
        const size_t scOffset = pos;
        const size_t payloadStart = pos + scLen;
        size_t nextPos = payloadStart;
        while (nextPos < data.size() && startCodeLengthAt(data, nextPos) == 0U) ++nextPos;
        const size_t payloadSize = nextPos - payloadStart;
        if (payloadSize > 0U) slices.push_back({scOffset, payloadStart, payloadSize});
        pos = nextPos;
    }
    return slices;
}

bool splitLengthPrefixedNals(std::span<const uint8_t> data, size_t lengthBytes,
                             std::vector<NalSlice>& out) {
    out.clear();
    if (lengthBytes != 1U && lengthBytes != 2U && lengthBytes != 4U) return false;
    size_t pos = 0U;
    while (pos < data.size()) {
        if (data.size() - pos < lengthBytes) {
            out.clear();
            return false;
        }
        uint32_t nalLen = 0U;
        for (size_t i = 0U; i < lengthBytes; ++i) {
            nalLen = (nalLen << 8U) | bits::u32(data[pos + i]);
        }
        const size_t payloadStart = pos + lengthBytes;
        if (nalLen > data.size() - payloadStart) {
            out.clear();
            return false;
        }
        if (nalLen > 0U) out.push_back({pos, payloadStart, nalLen});
        pos = payloadStart + nalLen;
    }
    return true;
}

std::vector<uint8_t> nalToRbsp(std::span<const uint8_t> nal) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(nal.size());
    uint32_t zeroCount = 0U;
    for (const uint8_t byte : nal) {
        if (zeroCount >= 2U && byte == 0x03U) {
            zeroCount = 0U;
            continue;
        }
        rbsp.push_back(byte);
        zeroCount = (byte == 0x00U) ? (zeroCount + 1U) : 0U;
    }
    return rbsp;
}

std::vector<uint8_t> rbspToNal(std::span<const uint8_t> rbsp) {
    std::vector<uint8_t> nal;
    nal.reserve(rbsp.size() + rbsp.size() / 64U);
    uint32_t zeroCount = 0U;
    for (const uint8_t byte : rbsp) {
        if (zeroCount == 2U && byte <= 0x03U) {
            nal.push_back(0x03U);
            zeroCount = 0U;
        }
        nal.push_back(byte);
        zeroCount = (byte == 0x00U) ? (zeroCount + 1U) : 0U;
    }
    return nal;
}

bool isAudOrFiller(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    if (nal.empty()) return false;
    if (codec == VideoCodec::H264) {
        const uint32_t nalType = bits::u32(nal[0]) & 0x1FU;
        return nalType == H264_NAL_AUD || nalType == H264_NAL_FILLER;
    }
    if (nal.size() < 2U) return false;
    const uint32_t nalType = (bits::u32(nal[0]) >> 1U) & 0x3FU;
    return nalType == HEVC_NAL_AUD || nalType == HEVC_NAL_FILLER;
}

bool inspectH264Sps(std::span<const uint8_t> spsNal, H264SpsInfo& out) {
    if (spsNal.size() < 4U) return false;
    if ((bits::u32(spsNal[0]) & 0x1FU) != H264_NAL_SPS) return false;
    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(1U));
    BitReader reader(rbsp);
    H264SpsParseState state{};
    if (!parseH264SpsPreVui(reader, state)) return false;
    if (!parseH264Vui(reader, state)) return false;
    out = state.info;
    return true;
}

std::optional<std::vector<uint8_t>> patchH264SpsLowLatency(std::span<const uint8_t> spsNal) {
    if (spsNal.size() < 4U) return std::nullopt;
    if ((bits::u32(spsNal[0]) & 0x1FU) != H264_NAL_SPS) return std::nullopt;

    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(1U));
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return std::nullopt;

    BitReader reader(rbsp);
    H264SpsParseState state{};
    if (!parseH264SpsPreVui(reader, state)) return std::nullopt;
    if (!parseH264Vui(reader, state)) return std::nullopt;
    if (reader.bitPos() > *stopBitPos) return std::nullopt;

    BitWriter writer;
    if (!state.info.vuiPresent) {
        writer.copyRangeFrom(reader, 0U, state.vuiFlagBitPos);
        writer.writeFlag(true);  // vui_parameters_present_flag
        writer.writeFlag(false); // aspect_ratio_info_present_flag
        writer.writeFlag(false); // overscan_info_present_flag
        writeBt709VideoSignalType(writer, VUI_VIDEO_FORMAT_UNSPECIFIED);
        writer.writeFlag(false); // chroma_loc_info_present_flag
        writer.writeFlag(false); // timing_info_present_flag
        writer.writeFlag(false); // nal_hrd_parameters_present_flag
        writer.writeFlag(false); // vcl_hrd_parameters_present_flag
        writer.writeFlag(false); // pic_struct_present_flag
        writer.writeFlag(true);  // bitstream_restriction_flag
    } else {
        writer.copyRangeFrom(reader, 0U, state.videoSignalTypeBitPos);
        const uint8_t format = state.info.videoSignalTypePresent ? state.info.videoFormat
                                                                 : VUI_VIDEO_FORMAT_UNSPECIFIED;
        writeBt709VideoSignalType(writer, format);
        writer.copyRangeFrom(reader, state.videoSignalTypeEndBitPos,
                             state.restrictionFlagBitPos - state.videoSignalTypeEndBitPos);
        writer.writeFlag(true); // bitstream_restriction_flag
    }

    writer.writeFlag(state.mvOverPicBoundaries);
    writer.writeUe(state.maxBytesPerPicDenom);
    writer.writeUe(state.maxBitsPerMbDenom);
    writer.writeUe(state.log2MaxMvLengthH);
    writer.writeUe(state.log2MaxMvLengthV);
    writer.writeUe(0U);                                              // max_num_reorder_frames = 0
    writer.writeUe(std::min<uint32_t>(1U, state.info.maxRefFrames)); // <= max_num_ref_frames
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToNal(writer.bytes());
    std::vector<uint8_t> out;
    out.reserve(1U + escaped.size());
    out.push_back(spsNal[0]);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

bool inspectHevcSps(std::span<const uint8_t> spsNal, HevcSpsInfo& out) {
    if (spsNal.size() < 16U || !isBaseLayerHevcSps(spsNal)) return false;
    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(2U));
    BitReader reader(rbsp);
    HevcSpsParseState state{};
    if (!parseHevcSpsPrefix(reader, state)) return false;
    out = state.info;
    return true;
}

std::optional<std::vector<uint8_t>> patchHevcSpsLowLatency(std::span<const uint8_t> spsNal) {
    if (spsNal.size() < 16U || !isBaseLayerHevcSps(spsNal)) return std::nullopt;
    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(2U));
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return std::nullopt;

    BitReader reader(rbsp);
    HevcSpsParseState state{};
    if (!parseHevcSpsPrefix(reader, state)) return std::nullopt;
    if (*stopBitPos < state.orderingEndBitPos) return std::nullopt;

    BitWriter writer;
    writer.copyRangeFrom(reader, 0U, state.orderingStartBitPos);
    for (size_t i = 0U; i < state.layerCount; ++i) {
        writer.writeUe(state.layers[i].maxDecPicBufferingMinus1);
        writer.writeUe(0U); // sps_max_num_reorder_pics = 0
        writer.writeUe(0U); // sps_max_latency_increase_plus1 = 0
    }
    writer.copyRangeFrom(reader, state.orderingEndBitPos, *stopBitPos - state.orderingEndBitPos);
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToNal(writer.bytes());
    std::vector<uint8_t> out;
    out.reserve(2U + escaped.size());
    out.push_back(spsNal[0]);
    out.push_back(spsNal[1]);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

bool extractH264SpsPps(std::span<const uint8_t> annexB, H264ParameterSets& out) {
    out.sps.clear();
    out.pps.clear();
    for (const NalSlice& slice : splitAnnexBNals(annexB)) {
        const auto nal = annexB.subspan(slice.payloadOffset, slice.payloadSize);
        const uint32_t nalType = bits::u32(nal[0]) & 0x1FU;
        if (nalType == H264_NAL_SPS && out.sps.empty()) {
            out.sps.assign(nal.begin(), nal.end());
        } else if (nalType == H264_NAL_PPS && out.pps.empty()) {
            out.pps.assign(nal.begin(), nal.end());
        }
    }
    return !out.sps.empty() && !out.pps.empty();
}

bool extractHevcVpsSpsPps(std::span<const uint8_t> annexB, HevcParameterSets& out) {
    out.vps.clear();
    out.sps.clear();
    out.pps.clear();
    for (const NalSlice& slice : splitAnnexBNals(annexB)) {
        if (slice.payloadSize < 2U) continue;
        const auto nal = annexB.subspan(slice.payloadOffset, slice.payloadSize);
        const uint32_t nalType = (bits::u32(nal[0]) >> 1U) & 0x3FU;
        if (nalType == HEVC_NAL_VPS && out.vps.empty()) {
            out.vps.assign(nal.begin(), nal.end());
        } else if (nalType == HEVC_NAL_SPS && out.sps.empty() && isBaseLayerHevcSps(nal)) {
            out.sps.assign(nal.begin(), nal.end());
        } else if (nalType == HEVC_NAL_PPS && out.pps.empty()) {
            out.pps.assign(nal.begin(), nal.end());
        }
    }
    return !out.vps.empty() && !out.sps.empty() && !out.pps.empty();
}

void appendAnnexBNal(std::span<const uint8_t> nal, std::vector<uint8_t>& out) {
    out.insert(out.end(), ANNEX_B_START_CODE.begin(), ANNEX_B_START_CODE.end());
    out.insert(out.end(), nal.begin(), nal.end());
}

bool normalizeAccessUnit(std::span<const uint8_t> input, const NormalizeOptions& options,
                         std::vector<uint8_t>& out) {
    out.clear();
    std::vector<NalSlice> slices;
    switch (options.inputFormat) {
    case BitstreamFormat::AnnexB:
        slices = splitAnnexBNals(input);
        break;
    case BitstreamFormat::LengthPrefixed1:
        if (!splitLengthPrefixedNals(input, 1U, slices)) return false;
        break;
    case BitstreamFormat::LengthPrefixed2:
        if (!splitLengthPrefixedNals(input, 2U, slices)) return false;
        break;
    case BitstreamFormat::LengthPrefixed4:
        if (!splitLengthPrefixedNals(input, 4U, slices)) return false;
        break;
    }

    for (const std::span<const uint8_t> extra : options.prependNals) {
        emitNormalizedNal(extra, options, out);
    }
    for (const NalSlice& slice : slices) {
        emitNormalizedNal(input.subspan(slice.payloadOffset, slice.payloadSize), options, out);
    }
    return true;
}

} // namespace satellite::screen
