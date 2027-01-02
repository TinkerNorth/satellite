// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal Annex-B / RBSP bitstream primitives shared by bitstream_vui.cpp,
// stream_headers.cpp, win_bitstream.cpp, linux_bitstream.cpp (VA-API packed
// headers), and mac_bitstream.cpp. Pure core, zero allocations on stack paths.
#pragma once

#include "core/bits.h"
#include "core/screen/bitstream_vui.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen::detail {

inline constexpr uint32_t MAX_EXP_GOLOMB_ZEROS = 31U;
inline constexpr size_t STACK_RBSP_CAPACITY = 1024U;
inline constexpr std::array<uint8_t, 4> ANNEX_B_START_CODE = {0x00U, 0x00U, 0x00U, 0x01U};

inline bool isStartCode3(std::span<const uint8_t> data, size_t pos) noexcept {
    return pos + 2U < data.size() && data[pos] == 0x00U && data[pos + 1U] == 0x00U &&
           data[pos + 2U] == 0x01U;
}

inline bool isStartCode4(std::span<const uint8_t> data, size_t pos) noexcept {
    return pos + 3U < data.size() && data[pos] == 0x00U && data[pos + 1U] == 0x00U &&
           data[pos + 2U] == 0x00U && data[pos + 3U] == 0x01U;
}

inline size_t startCodeLengthAt(std::span<const uint8_t> data, size_t pos) noexcept {
    if (isStartCode4(data, pos)) return 4U;
    if (isStartCode3(data, pos)) return 3U;
    return 0U;
}

// Advances `pos` past the next non-empty Annex-B NAL unit and fills `outSlice`.
inline bool nextAnnexBNalSlice(std::span<const uint8_t> data, size_t& pos,
                               NalSlice& outSlice) noexcept {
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
        pos = nextPos;
        const size_t payloadSize = nextPos - payloadStart;
        if (payloadSize > 0U) {
            outSlice = {scOffset, payloadStart, payloadSize};
            return true;
        }
    }
    return false;
}

inline uint8_t h264NalType(std::span<const uint8_t> nal) noexcept {
    return nal.empty() ? 0U : bits::lowByte(bits::u32(nal[0]) & 0x1FU);
}

inline uint8_t hevcNalType(std::span<const uint8_t> nal) noexcept {
    return nal.size() < 2U ? 0U : bits::lowByte((bits::u32(nal[0]) >> 1U) & 0x3FU);
}

inline bool isFillerNal(VideoCodec codec, std::span<const uint8_t> nal) noexcept {
    if (nal.empty()) return false;
    if (codec == VideoCodec::H264) return h264NalType(nal) == H264_NAL_FILLER;
    if (codec == VideoCodec::Hevc) return nal.size() >= 2U && hevcNalType(nal) == HEVC_NAL_FILLER;
    return false;
}

inline bool isH264HighProfile(uint8_t profileIdc) noexcept {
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

inline bool isBaseLayerHevcSps(std::span<const uint8_t> nal) noexcept {
    if (nal.size() < 2U) return false;
    const uint32_t nalType = (bits::u32(nal[0]) >> 1U) & 0x3FU;
    const uint32_t layerHigh = bits::u32(nal[0]) & 1U;
    const uint32_t layerLow = bits::u32(nal[1]) >> 3U;
    const uint32_t temporalIdPlus1 = bits::u32(nal[1]) & 0x07U;
    return nalType == HEVC_NAL_SPS && layerHigh == 0U && layerLow == 0U && temporalIdPlus1 != 0U;
}

inline bool nalToRbspStack(std::span<const uint8_t> nal,
                           std::array<uint8_t, STACK_RBSP_CAPACITY>& dst,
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

inline void appendEscapedAnnexBNal(std::span<const uint8_t> nalHeader,
                                   std::span<const uint8_t> rbsp, std::vector<uint8_t>& out) {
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

inline std::optional<size_t> findRbspStopBitPos(std::span<const uint8_t> rbsp) noexcept {
    size_t endByte = rbsp.size();
    while (endByte > 0U && rbsp[endByte - 1U] == 0x00U) --endByte;
    if (endByte == 0U) return std::nullopt;
    const uint8_t lastByte = rbsp[endByte - 1U];
    const auto trailingZeros = static_cast<uint32_t>(std::countr_zero(lastByte));
    return (endByte - 1U) * 8U + (7U - trailingZeros);
}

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

    void skipUe() noexcept { readUe(); }
    void skipSe() noexcept { readSe(); }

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

    void writeBits64(uint64_t value, uint32_t count) noexcept {
        if (count > 64U) return;
        for (uint32_t i = count; i > 0U; --i) { writeBit(((value >> (i - 1U)) & 1ULL) != 0ULL); }
    }

    void writeFlag(bool value) noexcept { writeBit(value); }

    void writeUe(uint64_t value) noexcept {
        if (value == UINT64_MAX) {
            overflow_ = true;
            return;
        }
        const uint64_t codeNum = value + 1ULL;
        const auto bitLen = static_cast<uint32_t>(std::bit_width(codeNum));
        const uint32_t leadingZeros = bitLen - 1U;
        for (uint32_t i = 0U; i < leadingZeros; ++i) writeBit(false);
        for (uint32_t i = bitLen; i > 0U; --i) { writeBit(((codeNum >> (i - 1U)) & 1ULL) != 0ULL); }
    }

    void writeSe(int32_t value) noexcept {
        const uint64_t mapped = (value > 0)
                                    ? (static_cast<uint64_t>(value) * 2ULL - 1ULL)
                                    : (static_cast<uint64_t>(-static_cast<int64_t>(value)) * 2ULL);
        writeUe(mapped);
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

    std::span<const uint8_t> bytes() const noexcept { return bytes_; }

  private:
    std::vector<uint8_t> bytes_;
    size_t bitCount_ = 0U;
};

} // namespace satellite::screen::detail
