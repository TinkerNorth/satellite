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
constexpr size_t STACK_RBSP_CAPACITY = 1024U;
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

class FixedBitWriter {
  public:
    void writeBit(bool bit) noexcept {
        const auto bitInByte = static_cast<uint32_t>(bitCount_ & 7U);
        if (bitInByte == 0U) {
            if (size_ >= bytes_.size()) {
                overflow_ = true;
                return;
            }
            bytes_[size_++] = 0U;
        }
        if (overflow_) return;
        if (bit) {
            const uint32_t updated = bits::u32(bytes_[size_ - 1U]) | (1U << (7U - bitInByte));
            bytes_[size_ - 1U] = bits::lowByte(updated);
        }
        ++bitCount_;
    }

    void writeBits(uint32_t value, uint32_t count) noexcept {
        if (count > 32U) return;
        for (uint32_t i = count; i > 0U; --i) { writeBit(bits::anySet(value, 1U << (i - 1U))); }
    }

    void writeFlag(bool value) noexcept { writeBit(value); }

    void writeUe(uint32_t value) noexcept {
        const uint64_t codeNum = bits::u64(value) + 1ULL;
        const auto bitLen = static_cast<uint32_t>(std::bit_width(codeNum));
        const uint32_t leadingZeros = bitLen - 1U;
        for (uint32_t i = 0U; i < leadingZeros; ++i) writeBit(false);
        for (uint32_t i = bitLen; i > 0U; --i) { writeBit(((codeNum >> (i - 1U)) & 1ULL) != 0ULL); }
    }

    void writeRbspTrailingBits() noexcept {
        writeBit(true);
        while ((bitCount_ & 7U) != 0U) writeBit(false);
    }

    void copyRangeFrom(const BitReader& reader, size_t startBit, size_t bitCount) noexcept {
        for (size_t i = 0U; i < bitCount; ++i) writeBit(reader.bitAt(startBit + i));
    }

    bool overflow() const noexcept { return overflow_; }
    std::span<const uint8_t> bytes() const noexcept { return {bytes_.data(), size_}; }

  private:
    std::array<uint8_t, STACK_RBSP_CAPACITY> bytes_{};
    size_t size_ = 0U;
    size_t bitCount_ = 0U;
    bool overflow_ = false;
};

bool nalToRbspStack(std::span<const uint8_t> nal, std::array<uint8_t, STACK_RBSP_CAPACITY>& dst,
                    size_t& outSize) noexcept {
    outSize = 0U;
    uint32_t zeroCount = 0U;
    for (const uint8_t byte : nal) {
        if (zeroCount >= 2U && byte == 0x03U) {
            zeroCount = 0U;
            continue;
        }
        if (outSize >= dst.size()) return false;
        dst[outSize++] = byte;
        zeroCount = (byte == 0x00U) ? (zeroCount + 1U) : 0U;
    }
    return true;
}

void appendEscapedAnnexBNal(std::span<const uint8_t> nalHeader, std::span<const uint8_t> rbsp,
                            std::vector<uint8_t>& out) {
    out.insert(out.end(), ANNEX_B_START_CODE.begin(), ANNEX_B_START_CODE.end());
    out.insert(out.end(), nalHeader.begin(), nalHeader.end());
    uint32_t zeroCount = 0U;
    for (const uint8_t byte : rbsp) {
        if (zeroCount == 2U && byte <= 0x03U) {
            out.push_back(0x03U);
            zeroCount = 0U;
        }
        out.push_back(byte);
        zeroCount = (byte == 0x00U) ? (zeroCount + 1U) : 0U;
    }
}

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
    bool parsedThroughVuiFlag = false;
    size_t vuiFlagBitPos = 0U;
    bool parsedVuiSignalType = false;
    size_t videoSignalTypeBitPos = 0U;
    size_t videoSignalTypeEndBitPos = 0U;
};

void writeHevcVideoSignalType(BitWriter& writer, uint8_t videoFormat, ColorProfile profile) {
    writer.writeFlag(true); // video_signal_type_present_flag
    writer.writeBits(bits::u32(videoFormat) & 0x07U, 3U);
    writer.writeFlag(false); // video_full_range_flag = 0 (limited range)
    writer.writeFlag(true);  // colour_description_present_flag
    if (profile == ColorProfile::Hdr10PqBt2020Limited) {
        writer.writeBits(VUI_COLOUR_BT2020_PRIMARIES, 8U);
        writer.writeBits(VUI_TRANSFER_PQ_ST2084, 8U);
        writer.writeBits(VUI_MATRIX_BT2020_NCL, 8U);
    } else {
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
    }
}

bool skipHevcScalingListData(BitReader& reader) noexcept {
    for (uint32_t sizeId = 0U; sizeId < 4U; ++sizeId) {
        const uint32_t step = (sizeId == 3U) ? 3U : 1U;
        for (uint32_t matrixId = 0U; matrixId < 6U; matrixId += step) {
            if (!reader.readFlag()) {
                reader.skipUe(); // scaling_list_pred_matrix_id_delta
            } else {
                const uint32_t coefNum = std::min(64U, 1U << (4U + (sizeId << 1U)));
                if (sizeId > 1U) reader.skipSe(); // scaling_list_dc_coef_minus8
                for (uint32_t i = 0U; i < coefNum; ++i) reader.skipSe();
            }
            if (!reader.ok()) return false;
        }
    }
    return reader.ok();
}

bool skipHevcShortTermRefPicSets(BitReader& reader, uint32_t numSets) noexcept {
    constexpr uint32_t MAX_RPS = 64U;
    if (numSets > MAX_RPS) return false;
    std::array<uint32_t, MAX_RPS + 1U> numDeltaPocs{};
    for (uint32_t stRpsIdx = 0U; stRpsIdx < numSets; ++stRpsIdx) {
        const bool interPred = (stRpsIdx != 0U) && reader.readFlag();
        if (!reader.ok()) return false;
        if (interPred) {
            reader.skipBits(1U); // delta_rps_sign
            reader.skipUe();     // abs_delta_rps_minus1
            const uint32_t refPics = numDeltaPocs[stRpsIdx - 1U] + 1U;
            uint32_t count = 0U;
            for (uint32_t j = 0U; j < refPics; ++j) {
                const bool used = reader.readFlag();
                bool useDelta = true;
                if (!used) useDelta = reader.readFlag();
                if (!reader.ok()) return false;
                if (used || useDelta) ++count;
            }
            numDeltaPocs[stRpsIdx] = count;
        } else {
            const uint32_t numNeg = reader.readUe();
            const uint32_t numPos = reader.readUe();
            if (!reader.ok() || numNeg > 16U || numPos > 16U) return false;
            for (uint32_t i = 0U; i < numNeg; ++i) {
                reader.skipUe();
                reader.skipBits(1U);
            }
            for (uint32_t i = 0U; i < numPos; ++i) {
                reader.skipUe();
                reader.skipBits(1U);
            }
            numDeltaPocs[stRpsIdx] = numNeg + numPos;
        }
        if (!reader.ok()) return false;
    }
    return reader.ok();
}

// Parses HEVC SPS elements past sub-layer ordering to locate vui_parameters_present_flag
// and video_signal_type_present_flag. Returns false (leaving parsedThroughVuiFlag=false)
// for minimal synthetic SPSs truncated before VUI while keeping prefix fields valid.
bool parseHevcSpsTailAndVui(BitReader& reader, uint32_t log2MaxPocMinus4, HevcSpsParseState& state,
                            size_t stopBitPos) noexcept {
    if (reader.bitPos() >= stopBitPos) return false;
    reader.skipUe(); // log2_min_luma_coding_block_size_minus3
    reader.skipUe(); // log2_diff_max_min_luma_coding_block_size
    reader.skipUe(); // log2_min_luma_transform_block_size_minus2
    reader.skipUe(); // log2_diff_max_min_luma_transform_block_size
    reader.skipUe(); // max_transform_hierarchy_depth_inter
    reader.skipUe(); // max_transform_hierarchy_depth_intra
    if (!reader.ok() || reader.bitPos() >= stopBitPos) return false;

    const bool scalingListEnabled = reader.readFlag();
    if (scalingListEnabled && reader.readFlag()) {
        if (!skipHevcScalingListData(reader)) return false;
    }
    reader.skipBits(1U); // amp_enabled_flag
    reader.skipBits(1U); // sample_adaptive_offset_enabled_flag
    const bool pcmEnabled = reader.readFlag();
    if (pcmEnabled) {
        reader.skipBits(8U); // pcm_sample_bit_depth luma/chroma
        reader.skipUe();     // log2_min_pcm_luma_coding_block_size_minus3
        reader.skipUe();     // log2_diff_max_min_pcm_luma_coding_block_size
        reader.skipBits(1U); // pcm_loop_filter_disabled_flag
    }
    if (!reader.ok() || reader.bitPos() >= stopBitPos) return false;

    const uint32_t numShortTermRps = reader.readUe();
    if (!reader.ok() || !skipHevcShortTermRefPicSets(reader, numShortTermRps)) return false;

    const bool longTermRefPicsPresent = reader.readFlag();
    if (longTermRefPicsPresent) {
        const uint32_t numLt = reader.readUe();
        if (!reader.ok() || numLt > 32U) return false;
        const uint32_t pocBits = log2MaxPocMinus4 + 4U;
        for (uint32_t i = 0U; i < numLt; ++i) {
            reader.skipBits(pocBits);
            reader.skipBits(1U);
        }
    }
    reader.skipBits(1U); // sps_temporal_mvp_enabled_flag
    reader.skipBits(1U); // strong_intra_smoothing_enabled_flag
    if (!reader.ok() || reader.bitPos() >= stopBitPos) return false;

    state.vuiFlagBitPos = reader.bitPos();
    state.info.vuiPresent = reader.readFlag();
    if (!reader.ok() || reader.bitPos() > stopBitPos) return false;
    state.parsedThroughVuiFlag = true;

    if (!state.info.vuiPresent) return true;

    if (reader.readFlag()) { // aspect_ratio_info_present_flag
        const uint32_t aspectIdc = reader.readBits(8U);
        if (aspectIdc == H264_EXTENDED_SAR) reader.skipBits(32U);
    }
    if (reader.readFlag()) reader.skipBits(1U); // overscan_info_present_flag
    if (!reader.ok() || reader.bitPos() > stopBitPos) return false;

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
    if (!reader.ok() || reader.bitPos() > stopBitPos) return false;
    state.parsedVuiSignalType = true;
    return true;
}

void writeLeb128(uint64_t value, std::vector<uint8_t>& out) {
    do {
        auto byte = static_cast<uint8_t>(value & 0x7FULL);
        value >>= 7U;
        if (value != 0ULL) byte = bits::lowByte(bits::u32(byte) | 0x80U);
        out.push_back(byte);
    } while (value != 0ULL);
}

void appendAv1MetadataObu(uint8_t metadataType, std::span<const uint8_t> payload,
                          std::vector<uint8_t>& out) {
    // OBU header: forbidden=0, obu_type=5 (OBU_METADATA), extension=0, has_size=1, reserved=0.
    // AV1 §5.3.1 requires trailing_bits() (trailing_one_bit=1 + 7 zero bits = 0x80) at the end
    // of every byte-aligned non-tile OBU.
    const uint8_t header = bits::lowByte((bits::u32(AV1_OBU_METADATA) << 3U) | 0x02U);
    out.push_back(header);
    std::vector<uint8_t> typeBytes;
    writeLeb128(metadataType, typeBytes);
    writeLeb128(typeBytes.size() + payload.size() + 1U, out);
    out.insert(out.end(), typeBytes.begin(), typeBytes.end());
    out.insert(out.end(), payload.begin(), payload.end());
    out.push_back(0x80U);
}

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

bool parseHevcSpsPrefix(BitReader& reader, HevcSpsParseState& state,
                        uint32_t& outLog2MaxPocMinus4) noexcept {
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
    outLog2MaxPocMinus4 = log2MaxPoc;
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

enum class StackPatchStatus : uint8_t { Patched, Invalid, Overflow };

StackPatchStatus emitPatchedH264SpsStack(std::span<const uint8_t> spsNal,
                                         std::vector<uint8_t>& out) {
    if (spsNal.size() < 4U) return StackPatchStatus::Invalid;
    if ((bits::u32(spsNal[0]) & 0x1FU) != H264_NAL_SPS) return StackPatchStatus::Invalid;

    std::array<uint8_t, STACK_RBSP_CAPACITY> rbspBuf{};
    size_t rbspLen = 0U;
    if (!nalToRbspStack(spsNal.subspan(1U), rbspBuf, rbspLen)) return StackPatchStatus::Overflow;
    const std::span<const uint8_t> rbsp(rbspBuf.data(), rbspLen);
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return StackPatchStatus::Invalid;

    BitReader reader(rbsp);
    H264SpsParseState state{};
    if (!parseH264SpsPreVui(reader, state)) return StackPatchStatus::Invalid;
    if (!parseH264Vui(reader, state)) return StackPatchStatus::Invalid;
    if (reader.bitPos() > *stopBitPos) return StackPatchStatus::Invalid;

    FixedBitWriter writer;
    if (!state.info.vuiPresent) {
        writer.copyRangeFrom(reader, 0U, state.vuiFlagBitPos);
        writer.writeFlag(true);  // vui_parameters_present_flag
        writer.writeFlag(false); // aspect_ratio_info_present_flag
        writer.writeFlag(false); // overscan_info_present_flag
        writer.writeFlag(true);  // video_signal_type_present_flag
        writer.writeBits(VUI_VIDEO_FORMAT_UNSPECIFIED, 3U);
        writer.writeFlag(false); // video_full_range_flag = 0 (limited range)
        writer.writeFlag(true);  // colour_description_present_flag
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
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
        writer.writeFlag(true);
        writer.writeBits(format, 3U);
        writer.writeFlag(false);
        writer.writeFlag(true);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.writeBits(VUI_COLOUR_BT709, 8U);
        writer.copyRangeFrom(reader, state.videoSignalTypeEndBitPos,
                             state.restrictionFlagBitPos - state.videoSignalTypeEndBitPos);
        writer.writeFlag(true); // bitstream_restriction_flag
    }

    writer.writeFlag(state.mvOverPicBoundaries);
    writer.writeUe(state.maxBytesPerPicDenom);
    writer.writeUe(state.maxBitsPerMbDenom);
    writer.writeUe(state.log2MaxMvLengthH);
    writer.writeUe(state.log2MaxMvLengthV);
    writer.writeUe(0U);                      // max_num_reorder_frames = 0
    writer.writeUe(state.info.maxRefFrames); // H.264 Annex E.2.1: >= max_num_ref_frames
    writer.writeRbspTrailingBits();
    if (writer.overflow()) return StackPatchStatus::Overflow;

    appendEscapedAnnexBNal(spsNal.first(1U), writer.bytes(), out);
    return StackPatchStatus::Patched;
}

StackPatchStatus emitPatchedHevcSpsStack(std::span<const uint8_t> spsNal, ColorProfile profile,
                                         std::vector<uint8_t>& out) {
    if (spsNal.size() < 16U || !isBaseLayerHevcSps(spsNal)) return StackPatchStatus::Invalid;

    std::array<uint8_t, STACK_RBSP_CAPACITY> rbspBuf{};
    size_t rbspLen = 0U;
    if (!nalToRbspStack(spsNal.subspan(2U), rbspBuf, rbspLen)) return StackPatchStatus::Overflow;
    const std::span<const uint8_t> rbsp(rbspBuf.data(), rbspLen);
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return StackPatchStatus::Invalid;

    BitReader reader(rbsp);
    HevcSpsParseState state{};
    uint32_t log2MaxPocMinus4 = 0U;
    if (!parseHevcSpsPrefix(reader, state, log2MaxPocMinus4)) return StackPatchStatus::Invalid;
    if (*stopBitPos < state.orderingEndBitPos) return StackPatchStatus::Invalid;

    parseHevcSpsTailAndVui(reader, log2MaxPocMinus4, state, *stopBitPos);

    FixedBitWriter writer;
    writer.copyRangeFrom(reader, 0U, state.orderingStartBitPos);
    for (size_t i = 0U; i < state.layerCount; ++i) {
        writer.writeUe(state.layers[i].maxDecPicBufferingMinus1);
        writer.writeUe(0U); // sps_max_num_reorder_pics = 0
        writer.writeUe(0U); // sps_max_latency_increase_plus1 = 0
    }

    const auto writeHevcSig = [&](uint8_t format) noexcept {
        writer.writeFlag(true); // video_signal_type_present_flag
        writer.writeBits(format, 3U);
        writer.writeFlag(false); // video_full_range_flag = 0 (limited)
        writer.writeFlag(true);  // colour_description_present_flag
        if (profile == ColorProfile::Hdr10PqBt2020Limited) {
            writer.writeBits(VUI_COLOUR_BT2020_PRIMARIES, 8U);
            writer.writeBits(VUI_TRANSFER_PQ_ST2084, 8U);
            writer.writeBits(VUI_MATRIX_BT2020_NCL, 8U);
        } else {
            writer.writeBits(VUI_COLOUR_BT709, 8U);
            writer.writeBits(VUI_COLOUR_BT709, 8U);
            writer.writeBits(VUI_COLOUR_BT709, 8U);
        }
    };

    const bool rewriteVui =
        (profile == ColorProfile::Hdr10PqBt2020Limited) && state.parsedThroughVuiFlag;
    if (rewriteVui && !state.info.vuiPresent) {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             state.vuiFlagBitPos - state.orderingEndBitPos);
        writer.writeFlag(true);  // vui_parameters_present_flag
        writer.writeFlag(false); // aspect_ratio_info_present_flag
        writer.writeFlag(false); // overscan_info_present_flag
        writeHevcSig(VUI_VIDEO_FORMAT_UNSPECIFIED);
        writer.writeFlag(false); // chroma_loc_info_present_flag
        writer.writeFlag(false); // neutral_chroma_indication_flag
        writer.writeFlag(false); // field_seq_flag
        writer.writeFlag(false); // frame_field_info_present_flag
        writer.writeFlag(false); // default_display_window_flag
        writer.writeFlag(false); // vui_timing_info_present_flag
        writer.writeFlag(false); // bitstream_restriction_flag
        writer.copyRangeFrom(reader, state.vuiFlagBitPos + 1U,
                             *stopBitPos - (state.vuiFlagBitPos + 1U));
    } else if (rewriteVui && state.parsedVuiSignalType) {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             state.videoSignalTypeBitPos - state.orderingEndBitPos);
        const uint8_t format = state.info.videoSignalTypePresent ? state.info.videoFormat
                                                                 : VUI_VIDEO_FORMAT_UNSPECIFIED;
        writeHevcSig(format);
        writer.copyRangeFrom(reader, state.videoSignalTypeEndBitPos,
                             *stopBitPos - state.videoSignalTypeEndBitPos);
    } else {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             *stopBitPos - state.orderingEndBitPos);
    }
    writer.writeRbspTrailingBits();
    if (writer.overflow()) return StackPatchStatus::Overflow;

    appendEscapedAnnexBNal(spsNal.first(2U), writer.bytes(), out);
    return StackPatchStatus::Patched;
}

void emitHevcHdr10SeiStack(const Hdr10MasteringMetadata& meta, std::vector<uint8_t>& out) {
    std::array<uint8_t, 33> rbsp{};
    size_t p = 0U;
    rbsp[p++] = HEVC_SEI_MASTERING_DISPLAY;
    rbsp[p++] = 24U;
    for (size_t i = 0U; i < 3U; ++i) {
        bits::storeBe16(rbsp.data() + p, meta.displayPrimariesX[i]);
        p += 2U;
        bits::storeBe16(rbsp.data() + p, meta.displayPrimariesY[i]);
        p += 2U;
    }
    bits::storeBe16(rbsp.data() + p, meta.whitePointX);
    p += 2U;
    bits::storeBe16(rbsp.data() + p, meta.whitePointY);
    p += 2U;
    bits::storeBe32(rbsp.data() + p, meta.maxMasteringLuminance);
    p += 4U;
    bits::storeBe32(rbsp.data() + p, meta.minMasteringLuminance);
    p += 4U;

    rbsp[p++] = HEVC_SEI_CONTENT_LIGHT_LEVEL;
    rbsp[p++] = 4U;
    bits::storeBe16(rbsp.data() + p, meta.maxContentLightLevel);
    p += 2U;
    bits::storeBe16(rbsp.data() + p, meta.maxFrameAverageLightLevel);
    p += 2U;
    rbsp[p++] = 0x80U; // rbsp_trailing_bits

    const std::array<uint8_t, 2> header = {bits::lowByte(bits::u32(HEVC_NAL_PREFIX_SEI) << 1U),
                                           0x01U};
    appendEscapedAnnexBNal(header, std::span<const uint8_t>(rbsp.data(), p), out);
}

void emitNormalizedNal(std::span<const uint8_t> nal, const NormalizeOptions& options,
                       std::vector<uint8_t>& out) {
    if (nal.empty()) return;
    if (options.stripAudAndFiller && isAudOrFiller(options.codec, nal)) return;
    if (options.patchSps) {
        if (options.codec == VideoCodec::H264 && (bits::u32(nal[0]) & 0x1FU) == H264_NAL_SPS) {
            const StackPatchStatus st = emitPatchedH264SpsStack(nal, out);
            if (st == StackPatchStatus::Patched) return;
            if (st == StackPatchStatus::Overflow) {
                if (const auto patched = patchH264SpsLowLatency(nal)) {
                    appendAnnexBNal(*patched, out);
                    return;
                }
            }
        } else if (options.codec == VideoCodec::Hevc && isBaseLayerHevcSps(nal)) {
            const StackPatchStatus st = emitPatchedHevcSpsStack(nal, options.colorProfile, out);
            if (st == StackPatchStatus::Patched) {
                if (options.colorProfile == ColorProfile::Hdr10PqBt2020Limited &&
                    options.hdr10Metadata) {
                    emitHevcHdr10SeiStack(*options.hdr10Metadata, out);
                }
                return;
            }
            if (st == StackPatchStatus::Overflow) {
                if (const auto patched = patchHevcSpsLowLatency(nal, options.colorProfile)) {
                    appendAnnexBNal(*patched, out);
                    if (options.colorProfile == ColorProfile::Hdr10PqBt2020Limited &&
                        options.hdr10Metadata) {
                        emitHevcHdr10SeiStack(*options.hdr10Metadata, out);
                    }
                    return;
                }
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
    writer.writeUe(0U);                      // max_num_reorder_frames = 0
    writer.writeUe(state.info.maxRefFrames); // H.264 Annex E.2.1: >= max_num_ref_frames
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToNal(writer.bytes());
    std::vector<uint8_t> out(1U + escaped.size());
    out[0] = spsNal[0];
    std::copy(escaped.begin(), escaped.end(), out.begin() + 1);
    return out;
}

bool inspectHevcSps(std::span<const uint8_t> spsNal, HevcSpsInfo& out) {
    if (spsNal.size() < 16U || !isBaseLayerHevcSps(spsNal)) return false;
    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(2U));
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    BitReader reader(rbsp);
    HevcSpsParseState state{};
    uint32_t log2MaxPocMinus4 = 0U;
    if (!parseHevcSpsPrefix(reader, state, log2MaxPocMinus4)) return false;
    if (stopBitPos) { parseHevcSpsTailAndVui(reader, log2MaxPocMinus4, state, *stopBitPos); }
    out = state.info;
    return true;
}

std::optional<std::vector<uint8_t>> patchHevcSpsLowLatency(std::span<const uint8_t> spsNal,
                                                           ColorProfile profile) {
    if (spsNal.size() < 16U || !isBaseLayerHevcSps(spsNal)) return std::nullopt;
    const std::vector<uint8_t> rbsp = nalToRbsp(spsNal.subspan(2U));
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return std::nullopt;

    BitReader reader(rbsp);
    HevcSpsParseState state{};
    uint32_t log2MaxPocMinus4 = 0U;
    if (!parseHevcSpsPrefix(reader, state, log2MaxPocMinus4)) return std::nullopt;
    if (*stopBitPos < state.orderingEndBitPos) return std::nullopt;

    parseHevcSpsTailAndVui(reader, log2MaxPocMinus4, state, *stopBitPos);

    BitWriter writer;
    writer.copyRangeFrom(reader, 0U, state.orderingStartBitPos);
    for (size_t i = 0U; i < state.layerCount; ++i) {
        writer.writeUe(state.layers[i].maxDecPicBufferingMinus1);
        writer.writeUe(0U); // sps_max_num_reorder_pics = 0
        writer.writeUe(0U); // sps_max_latency_increase_plus1 = 0
    }

    const bool rewriteVui =
        (profile == ColorProfile::Hdr10PqBt2020Limited) && state.parsedThroughVuiFlag;
    if (rewriteVui && !state.info.vuiPresent) {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             state.vuiFlagBitPos - state.orderingEndBitPos);
        writer.writeFlag(true);  // vui_parameters_present_flag
        writer.writeFlag(false); // aspect_ratio_info_present_flag
        writer.writeFlag(false); // overscan_info_present_flag
        writeHevcVideoSignalType(writer, VUI_VIDEO_FORMAT_UNSPECIFIED, profile);
        writer.writeFlag(false); // chroma_loc_info_present_flag
        writer.writeFlag(false); // neutral_chroma_indication_flag
        writer.writeFlag(false); // field_seq_flag
        writer.writeFlag(false); // frame_field_info_present_flag
        writer.writeFlag(false); // default_display_window_flag
        writer.writeFlag(false); // vui_timing_info_present_flag
        writer.writeFlag(false); // bitstream_restriction_flag
        writer.copyRangeFrom(reader, state.vuiFlagBitPos + 1U,
                             *stopBitPos - (state.vuiFlagBitPos + 1U));
    } else if (rewriteVui && state.parsedVuiSignalType) {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             state.videoSignalTypeBitPos - state.orderingEndBitPos);
        const uint8_t format = state.info.videoSignalTypePresent ? state.info.videoFormat
                                                                 : VUI_VIDEO_FORMAT_UNSPECIFIED;
        writeHevcVideoSignalType(writer, format, profile);
        writer.copyRangeFrom(reader, state.videoSignalTypeEndBitPos,
                             *stopBitPos - state.videoSignalTypeEndBitPos);
    } else {
        writer.copyRangeFrom(reader, state.orderingEndBitPos,
                             *stopBitPos - state.orderingEndBitPos);
    }
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToNal(writer.bytes());
    std::vector<uint8_t> out(2U + escaped.size());
    out[0] = spsNal[0];
    out[1] = spsNal[1];
    std::copy(escaped.begin(), escaped.end(), out.begin() + 2);
    return out;
}

std::vector<uint8_t> buildHevcHdr10SeiNal(const Hdr10MasteringMetadata& meta) {
    // Payload 1: SEI 137 (Mastering Display Colour Volume, 24 bytes).
    // Payload 2: SEI 144 (Content Light Level Info, 4 bytes).
    // Plus trailing RBSP stop bit 0x80.
    std::array<uint8_t, 33> rbsp{};
    size_t p = 0U;
    rbsp[p++] = HEVC_SEI_MASTERING_DISPLAY;
    rbsp[p++] = 24U;
    for (size_t i = 0U; i < 3U; ++i) {
        bits::storeBe16(rbsp.data() + p, meta.displayPrimariesX[i]);
        p += 2U;
        bits::storeBe16(rbsp.data() + p, meta.displayPrimariesY[i]);
        p += 2U;
    }
    bits::storeBe16(rbsp.data() + p, meta.whitePointX);
    p += 2U;
    bits::storeBe16(rbsp.data() + p, meta.whitePointY);
    p += 2U;
    bits::storeBe32(rbsp.data() + p, meta.maxMasteringLuminance);
    p += 4U;
    bits::storeBe32(rbsp.data() + p, meta.minMasteringLuminance);
    p += 4U;

    rbsp[p++] = HEVC_SEI_CONTENT_LIGHT_LEVEL;
    rbsp[p++] = 4U;
    bits::storeBe16(rbsp.data() + p, meta.maxContentLightLevel);
    p += 2U;
    bits::storeBe16(rbsp.data() + p, meta.maxFrameAverageLightLevel);
    p += 2U;

    rbsp[p++] = 0x80U; // rbsp_trailing_bits

    const std::vector<uint8_t> escaped = rbspToNal(std::span<const uint8_t>(rbsp.data(), p));
    std::vector<uint8_t> nal(2U + escaped.size());
    nal[0] = bits::lowByte(bits::u32(HEVC_NAL_PREFIX_SEI) << 1U);
    nal[1] = 0x01U; // nuh_temporal_id_plus1 = 1
    std::copy(escaped.begin(), escaped.end(), nal.begin() + 2);
    return nal;
}

Av1ColorConfig av1ColorConfigFor(ColorProfile profile) noexcept {
    if (profile == ColorProfile::Hdr10PqBt2020Limited) {
        return {VUI_COLOUR_BT2020_PRIMARIES, VUI_TRANSFER_PQ_ST2084, VUI_MATRIX_BT2020_NCL, false,
                10U};
    }
    return {VUI_COLOUR_BT709, VUI_COLOUR_BT709, VUI_COLOUR_BT709, false, 8U};
}

std::vector<uint8_t> buildAv1Hdr10MetadataObus(const Hdr10MasteringMetadata& meta) {
    // AV1 §6.7.4 metadata_hdr_mdcv: 3 primaries (R,G,B or G,B,R in 0.16 fixed point),
    // white point (0.16), max luminance (24.8 fixed point), min luminance (18.14).
    // Convert SMPTE ST 2086 units (1/50000 chromaticity, 1/10000 nits) to AV1 fixed-point.
    const auto toChroma16 = [](uint16_t st2086) noexcept -> uint16_t {
        const uint64_t scaled = (uint64_t{st2086} * 65536ULL + 25000ULL) / 50000ULL;
        return static_cast<uint16_t>(std::min<uint64_t>(scaled, UINT16_MAX));
    };
    const uint32_t maxLum24_8 = static_cast<uint32_t>(std::min<uint64_t>(
        (uint64_t{meta.maxMasteringLuminance} * 256ULL + 5000ULL) / 10000ULL, UINT32_MAX));
    const uint32_t minLum18_14 = static_cast<uint32_t>(std::min<uint64_t>(
        (uint64_t{meta.minMasteringLuminance} * 16384ULL + 5000ULL) / 10000ULL, UINT32_MAX));

    std::array<uint8_t, 24> mdcv{};
    size_t p = 0U;
    for (size_t i = 0U; i < 3U; ++i) {
        bits::storeBe16(mdcv.data() + p, toChroma16(meta.displayPrimariesX[i]));
        p += 2U;
        bits::storeBe16(mdcv.data() + p, toChroma16(meta.displayPrimariesY[i]));
        p += 2U;
    }
    bits::storeBe16(mdcv.data() + p, toChroma16(meta.whitePointX));
    p += 2U;
    bits::storeBe16(mdcv.data() + p, toChroma16(meta.whitePointY));
    p += 2U;
    bits::storeBe32(mdcv.data() + p, maxLum24_8);
    p += 4U;
    bits::storeBe32(mdcv.data() + p, minLum18_14);
    p += 4U;

    std::array<uint8_t, 4> cll{};
    bits::storeBe16(cll.data(), meta.maxContentLightLevel);
    bits::storeBe16(cll.data() + 2U, meta.maxFrameAverageLightLevel);

    std::vector<uint8_t> out;
    out.reserve(40U);
    appendAv1MetadataObu(AV1_METADATA_TYPE_HDR_MDCV, mdcv, out);
    appendAv1MetadataObu(AV1_METADATA_TYPE_HDR_CLL, cll, out);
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
    for (const std::span<const uint8_t> extra : options.prependNals) {
        emitNormalizedNal(extra, options, out);
    }

    // Stream Annex-B NALs directly without allocating a temporary NalSlice vector
    // on the hot frame path.
    if (options.inputFormat == BitstreamFormat::AnnexB) {
        size_t pos = 0U;
        while (pos < input.size()) {
            const size_t scLen = startCodeLengthAt(input, pos);
            if (scLen == 0U) {
                ++pos;
                continue;
            }
            const size_t payloadStart = pos + scLen;
            size_t nextPos = payloadStart;
            while (nextPos < input.size() && startCodeLengthAt(input, nextPos) == 0U) ++nextPos;
            const size_t payloadSize = nextPos - payloadStart;
            if (payloadSize > 0U) {
                emitNormalizedNal(input.subspan(payloadStart, payloadSize), options, out);
            }
            pos = nextPos;
        }
        return true;
    }

    size_t lengthBytes = 4U;
    switch (options.inputFormat) {
    case BitstreamFormat::LengthPrefixed1:
        lengthBytes = 1U;
        break;
    case BitstreamFormat::LengthPrefixed2:
        lengthBytes = 2U;
        break;
    case BitstreamFormat::LengthPrefixed4:
        lengthBytes = 4U;
        break;
    case BitstreamFormat::AnnexB:
        break;
    }
    // Validate first without allocating, then emit directly into `out`.
    size_t pos = 0U;
    while (pos < input.size()) {
        if (input.size() - pos < lengthBytes) {
            out.clear();
            return false;
        }
        uint32_t nalLen = 0U;
        for (size_t i = 0U; i < lengthBytes; ++i) {
            nalLen = (nalLen << 8U) | bits::u32(input[pos + i]);
        }
        const size_t payloadStart = pos + lengthBytes;
        if (nalLen > input.size() - payloadStart) {
            out.clear();
            return false;
        }
        pos = payloadStart + nalLen;
    }
    pos = 0U;
    while (pos < input.size()) {
        uint32_t nalLen = 0U;
        for (size_t i = 0U; i < lengthBytes; ++i) {
            nalLen = (nalLen << 8U) | bits::u32(input[pos + i]);
        }
        const size_t payloadStart = pos + lengthBytes;
        if (nalLen > 0U) { emitNormalizedNal(input.subspan(payloadStart, nalLen), options, out); }
        pos = payloadStart + nalLen;
    }
    return true;
}

} // namespace satellite::screen
