// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_bitstream.h"

#include "core/bits.h"
#include "core/screen/stream_headers.h"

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
constexpr uint32_t MAX_POC_CYCLE = 256U;
constexpr std::array<uint8_t, 4> ANNEX_B_START_CODE{0x00U, 0x00U, 0x00U, 0x01U};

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
        if (codeNum > 0xFFFFFFFFULL) {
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

    void skipUe() noexcept {
        if (readUe() == 0U && error_) return;
    }

    void skipSe() noexcept {
        if (readSe() == 0 && error_) return;
    }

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

void skipH264ScalingList(BitReader& reader, uint32_t listSize) noexcept {
    int32_t lastScale = 8;
    int32_t nextScale = 8;
    for (uint32_t j = 0U; j < listSize; ++j) {
        if (nextScale != 0) {
            const int32_t deltaScale = reader.readSe();
            if (!reader.ok()) return;
            nextScale = ((lastScale + deltaScale) % 256 + 256) % 256;
        }
        lastScale = (nextScale == 0) ? lastScale : nextScale;
    }
}

void skipH264HrdParameters(BitReader& reader) noexcept {
    const uint32_t cpbCntMinus1 = reader.readUe();
    if (!reader.ok() || cpbCntMinus1 >= MAX_CPB_CNT) return;
    reader.skipBits(8U);
    for (uint32_t i = 0U; i <= cpbCntMinus1; ++i) {
        reader.skipUe();
        reader.skipUe();
        reader.skipBits(1U);
        if (!reader.ok()) return;
    }
    reader.skipBits(20U);
}

struct H264SpsParseState {
    H264SpsInfo info;
    size_t vuiFlagBitPos = 0U;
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
        if (state.info.chromaFormatIdc > 3U) return false;
        if (state.info.chromaFormatIdc == 3U) separateColourPlane = reader.readFlag();
        state.info.bitDepthLuma = 8U + reader.readUe();
        state.info.bitDepthChroma = 8U + reader.readUe();
        reader.skipBits(1U);
        if (reader.readFlag()) {
            const uint32_t listCount = (state.info.chromaFormatIdc != 3U) ? 8U : 12U;
            for (uint32_t i = 0U; i < listCount; ++i) {
                if (reader.readFlag()) skipH264ScalingList(reader, (i < 6U) ? 16U : 64U);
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

    const uint32_t codedW = (widthInMbsMinus1 + 1U) * 16U;
    const uint32_t fieldFactor = frameMbsOnly ? 1U : 2U;
    const uint32_t codedH = (heightInMapUnitsMinus1 + 1U) * 16U * fieldFactor;
    const bool monochrome = (state.info.chromaFormatIdc == 0U) || separateColourPlane;
    const uint32_t cropUnitX = monochrome ? 1U : ((state.info.chromaFormatIdc == 3U) ? 1U : 2U);
    const uint32_t cropUnitY =
        (monochrome ? 1U : ((state.info.chromaFormatIdc == 1U) ? 2U : 1U)) * fieldFactor;
    const uint32_t cropW = (cropLeft + cropRight) * cropUnitX;
    const uint32_t cropH = (cropTop + cropBottom) * cropUnitY;
    state.info.width = (codedW > cropW) ? (codedW - cropW) : codedW;
    state.info.height = (codedH > cropH) ? (codedH - cropH) : codedH;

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
    if (reader.readFlag()) {
        reader.skipBits(4U);
        if (reader.readFlag()) reader.skipBits(24U);
    }
    if (reader.readFlag()) {
        const uint32_t topLoc = reader.readUe();
        const uint32_t botLoc = reader.readUe();
        if (!reader.ok() || topLoc > 5U || botLoc > 5U) return false;
    }
    if (reader.readFlag()) reader.skipBits(65U);

    const bool nalHrd = reader.readFlag();
    if (nalHrd) skipH264HrdParameters(reader);
    const bool vclHrd = reader.readFlag();
    if (vclHrd) skipH264HrdParameters(reader);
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

std::optional<size_t> findRbspStopBitPos(const std::vector<uint8_t>& rbsp) noexcept {
    size_t endByte = rbsp.size();
    while (endByte > 0U && rbsp[endByte - 1U] == 0x00U) --endByte;
    if (endByte == 0U) return std::nullopt;
    const uint8_t lastByte = rbsp[endByte - 1U];
    const auto trailingZeros = static_cast<uint32_t>(std::countr_zero(lastByte));
    return (endByte - 1U) * 8U + (7U - trailingZeros);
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

    state.info.bitDepthLuma = 8U + reader.readUe();
    state.info.bitDepthChroma = 8U + reader.readUe();
    const uint32_t log2MaxPoc = reader.readUe();
    const bool subLayerOrderingPresent = reader.readFlag();
    if (!reader.ok() || log2MaxPoc > 12U) return false;

    const bool monochrome = (state.info.chromaFormatIdc == 0U) || separateColourPlane;
    const uint32_t subWidthC = monochrome ? 1U : ((state.info.chromaFormatIdc == 3U) ? 1U : 2U);
    const uint32_t subHeightC = monochrome ? 1U : ((state.info.chromaFormatIdc == 1U) ? 2U : 1U);
    const uint32_t cropW = (cropLeft + cropRight) * subWidthC;
    const uint32_t cropH = (cropTop + cropBottom) * subHeightC;
    state.info.width = (codedW > cropW) ? (codedW - cropW) : codedW;
    state.info.height = (codedH > cropH) ? (codedH - cropH) : codedH;

    state.orderingStartBitPos = reader.bitPos();
    const uint8_t firstLayer = subLayerOrderingPresent ? 0U : state.info.subLayersMinus1;
    state.layerCount = 0U;
    for (uint8_t i = firstLayer; i <= state.info.subLayersMinus1; ++i) {
        HevcOrderingLayer layer{};
        layer.maxDecPicBufferingMinus1 = reader.readUe();
        layer.maxNumReorderPics = reader.readUe();
        layer.maxLatencyIncreasePlus1 = reader.readUe();
        if (!reader.ok()) return false;
        state.layers[state.layerCount++] = layer;
    }
    state.orderingEndBitPos = reader.bitPos();

    if (state.layerCount > 0U) {
        const HevcOrderingLayer& last = state.layers[state.layerCount - 1U];
        state.info.maxDecPicBufferingMinus1 = last.maxDecPicBufferingMinus1;
        state.info.maxNumReorderPics = last.maxNumReorderPics;
    }
    return true;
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
    }
    return false;
}

bool isSpsNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return h264NalType(nal) == H264_NAL_SPS;
    case VideoCodec::Hevc:
        return hevcNalType(nal) == HEVC_NAL_SPS;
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
    }
    return false;
}

void appendStartCodeAndNal(std::vector<uint8_t>& out, std::span<const uint8_t> nal) {
    out.insert(out.end(), ANNEX_B_START_CODE.begin(), ANNEX_B_START_CODE.end());
    out.insert(out.end(), nal.begin(), nal.end());
}

void appendParamOrPatchedSps(VideoCodec codec, std::span<const uint8_t> nal,
                             std::vector<uint8_t>& out) {
    if (isSpsNal(codec, nal)) {
        const std::optional<std::vector<uint8_t>> patched =
            (codec == VideoCodec::H264) ? patchH264SpsLowLatency(nal) : patchHevcSpsLowLatency(nal);
        if (patched) {
            appendStartCodeAndNal(out, *patched);
            return;
        }
    }
    appendStartCodeAndNal(out, nal);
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

std::vector<AnnexBNalSlice> splitAnnexBNals(std::span<const uint8_t> data) {
    std::vector<AnnexBNalSlice> slices;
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

std::vector<uint8_t> annexBToRbsp(std::span<const uint8_t> nal) {
    std::vector<uint8_t> rbsp;
    if (nal.empty()) return rbsp;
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

std::vector<uint8_t> rbspToAnnexB(std::span<const uint8_t> rbsp) {
    std::vector<uint8_t> nal;
    if (rbsp.empty()) return nal;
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

bool inspectH264Sps(std::span<const uint8_t> spsNal, H264SpsInfo& outInfo) {
    if (spsNal.size() < 4U || h264NalType(spsNal) != H264_NAL_SPS) return false;
    const std::vector<uint8_t> rbsp = annexBToRbsp(spsNal.subspan(1U));
    BitReader reader(rbsp);
    H264SpsParseState state{};
    if (!parseH264SpsPreVui(reader, state)) return false;
    if (!parseH264Vui(reader, state)) return false;
    outInfo = state.info;
    return true;
}

std::optional<std::vector<uint8_t>> patchH264SpsLowLatency(std::span<const uint8_t> spsNal) {
    if (spsNal.size() < 4U || h264NalType(spsNal) != H264_NAL_SPS) return std::nullopt;
    const std::vector<uint8_t> rbsp = annexBToRbsp(spsNal.subspan(1U));
    BitReader reader(rbsp);
    H264SpsParseState state{};
    if (!parseH264SpsPreVui(reader, state)) return std::nullopt;
    if (!parseH264Vui(reader, state)) return std::nullopt;

    const bool alreadyLowLatency = state.info.vuiPresent &&
                                   state.info.bitstreamRestrictionPresent &&
                                   state.info.maxNumReorderFrames == 0U &&
                                   state.info.maxDecFrameBuffering <= state.info.maxRefFrames;
    if (alreadyLowLatency) return std::vector<uint8_t>(spsNal.begin(), spsNal.end());

    BitWriter writer;
    if (!state.info.vuiPresent) {
        writer.copyRangeFrom(reader, 0U, state.vuiFlagBitPos);
        writer.writeFlag(true);
        // Minimal VUI: all 8 optional section flags clear before bitstream_restriction_flag.
        writer.writeBits(0U, 8U);
        writer.writeFlag(true);
    } else {
        writer.copyRangeFrom(reader, 0U, state.restrictionFlagBitPos);
        writer.writeFlag(true);
    }

    writer.writeFlag(state.mvOverPicBoundaries);
    writer.writeUe(state.maxBytesPerPicDenom);
    writer.writeUe(state.maxBitsPerMbDenom);
    writer.writeUe(state.log2MaxMvLengthH);
    writer.writeUe(state.log2MaxMvLengthV);
    writer.writeUe(0U);
    // ISO/IEC 14496-10 E.2.1: max_dec_frame_buffering >= max_num_ref_frames, and the
    // contract requires it to be no larger than max_num_ref_frames.
    writer.writeUe(state.info.maxRefFrames);
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToAnnexB(writer.bytes());
    std::vector<uint8_t> out;
    out.reserve(1U + escaped.size());
    out.push_back(spsNal[0]);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

bool inspectHevcSps(std::span<const uint8_t> spsNal, HevcSpsInfo& outInfo) {
    if (spsNal.size() < 16U || hevcNalType(spsNal) != HEVC_NAL_SPS) return false;
    const std::vector<uint8_t> rbsp = annexBToRbsp(spsNal.subspan(2U));
    BitReader reader(rbsp);
    HevcSpsParseState state{};
    if (!parseHevcSpsPrefix(reader, state)) return false;
    outInfo = state.info;
    return true;
}

std::optional<std::vector<uint8_t>> patchHevcSpsLowLatency(std::span<const uint8_t> spsNal) {
    if (spsNal.size() < 16U || hevcNalType(spsNal) != HEVC_NAL_SPS) return std::nullopt;
    const std::vector<uint8_t> rbsp = annexBToRbsp(spsNal.subspan(2U));
    const std::optional<size_t> stopBitPos = findRbspStopBitPos(rbsp);
    if (!stopBitPos) return std::nullopt;

    BitReader reader(rbsp);
    HevcSpsParseState state{};
    if (!parseHevcSpsPrefix(reader, state)) return std::nullopt;
    if (*stopBitPos < state.orderingEndBitPos) return std::nullopt;

    bool needsPatch = false;
    for (size_t i = 0U; i < state.layerCount; ++i) {
        if (state.layers[i].maxNumReorderPics != 0U) needsPatch = true;
    }
    if (!needsPatch) return std::vector<uint8_t>(spsNal.begin(), spsNal.end());

    BitWriter writer;
    writer.copyRangeFrom(reader, 0U, state.orderingStartBitPos);
    for (size_t i = 0U; i < state.layerCount; ++i) {
        const HevcOrderingLayer& layer = state.layers[i];
        writer.writeUe(layer.maxDecPicBufferingMinus1);
        writer.writeUe(0U);
        writer.writeUe(layer.maxLatencyIncreasePlus1);
    }
    const size_t tailBits = *stopBitPos - state.orderingEndBitPos;
    writer.copyRangeFrom(reader, state.orderingEndBitPos, tailBits);
    writer.writeRbspTrailingBits();

    const std::vector<uint8_t> escaped = rbspToAnnexB(writer.bytes());
    std::vector<uint8_t> out;
    out.reserve(2U + escaped.size());
    out.push_back(spsNal[0]);
    out.push_back(spsNal[1]);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

bool convertLengthPrefixedToAnnexB(VideoCodec codec, std::span<const uint8_t> sampleData,
                                   uint32_t nalLengthSize,
                                   std::span<const std::span<const uint8_t>> parameterSets,
                                   bool isKeyframe, std::vector<uint8_t>& out) {
    out.clear();
    if (nalLengthSize != 1U && nalLengthSize != 2U && nalLengthSize != 4U) return false;
    if (sampleData.empty()) return false;

    if (isKeyframe) {
        for (const std::span<const uint8_t> param : parameterSets) {
            if (!param.empty()) appendParamOrPatchedSps(codec, param, out);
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
        appendParamOrPatchedSps(codec, nal, out);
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
