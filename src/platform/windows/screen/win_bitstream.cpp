// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_bitstream.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

namespace satellite::screen {

namespace {

using Bytes = std::span<const uint8_t>;

constexpr uint32_t H264_NAL_SPS = 7U;
constexpr uint32_t H264_NAL_FILLER = 12U;
constexpr uint32_t HEVC_NAL_SPS = 33U;
constexpr uint32_t HEVC_NAL_FILLER = 38U;

struct WinNalSlice {
    size_t startCodeOffset = 0;
    size_t startCodeSize = 0;
    size_t payloadOffset = 0;
    size_t payloadSize = 0;
};

bool findNextStartCode(Bytes data, size_t from, size_t& outOffset, size_t& outSize) noexcept {
    for (size_t i = from; i + 2U < data.size(); i++) {
        if (data[i] != 0U || data[i + 1U] != 0U) continue;
        if (data[i + 2U] == 1U) {
            if (i > from && data[i - 1U] == 0U) {
                outOffset = i - 1U;
                outSize = 4U;
            } else {
                outOffset = i;
                outSize = 3U;
            }
            return true;
        }
    }
    return false;
}

bool nextNal(Bytes data, size_t& cursor, WinNalSlice& out) noexcept {
    size_t scOffset = 0;
    size_t scSize = 0;
    if (!findNextStartCode(data, cursor, scOffset, scSize)) return false;
    const size_t payload = scOffset + scSize;
    size_t nextScOffset = data.size();
    size_t nextScSize = 0;
    if (findNextStartCode(data, payload, nextScOffset, nextScSize)) {
        cursor = nextScOffset;
    } else {
        nextScOffset = data.size();
        cursor = data.size();
    }
    out = {scOffset, scSize, payload, nextScOffset - payload};
    return true;
}

uint32_t nalTypeOf(VideoCodec codec, Bytes payload) noexcept {
    if (payload.empty()) return 0xFFU;
    if (codec == VideoCodec::H264) return bits::u32(payload[0]) & 0x1FU;
    return (bits::u32(payload[0]) >> 1U) & 0x3FU;
}

bool isFillerNal(VideoCodec codec, Bytes payload) noexcept {
    const uint32_t type = nalTypeOf(codec, payload);
    return codec == VideoCodec::H264 ? (type == H264_NAL_FILLER) : (type == HEVC_NAL_FILLER);
}

bool isSpsNal(VideoCodec codec, Bytes payload) noexcept {
    if (payload.empty()) return false;
    if (codec == VideoCodec::H264) return (bits::u32(payload[0]) & 0x1FU) == H264_NAL_SPS;
    if (payload.size() < 2U) return false;
    const uint32_t layerHigh = bits::u32(payload[0]) & 1U;
    const uint32_t layerLow = bits::u32(payload[1]) >> 3U;
    return layerHigh == 0U && layerLow == 0U &&
           ((bits::u32(payload[0]) >> 1U) & 0x3FU) == HEVC_NAL_SPS;
}

std::vector<uint8_t> stripEmulationPrevention(Bytes ebsp) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(ebsp.size());
    uint32_t zeros = 0;
    for (const uint8_t b : ebsp) {
        if (zeros == 2U && b == 3U) {
            zeros = 0;
            continue;
        }
        rbsp.push_back(b);
        zeros = (b == 0U) ? std::min(zeros + 1U, 2U) : 0U;
    }
    return rbsp;
}

void appendWithEmulationPrevention(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>& out) {
    uint32_t zeros = 0;
    for (const uint8_t b : rbsp) {
        if (zeros == 2U && b <= 3U) {
            out.push_back(3U);
            zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0U) ? (zeros + 1U) : 0U;
    }
}

class RbspReader {
  public:
    explicit RbspReader(const std::vector<uint8_t>& rbsp) noexcept : rbsp_(rbsp) {
        // Trim trailing zero bytes and stop bit to find exact bit length of RBSP body.
        size_t len = rbsp_.size();
        while (len > 0U && rbsp_[len - 1U] == 0U) len--;
        if (len == 0U) {
            good_ = false;
            return;
        }
        const uint8_t last = rbsp_[len - 1U];
        uint32_t trailingZeros = 0;
        while (trailingZeros < 8U && ((bits::u32(last) >> trailingZeros) & 1U) == 0U) {
            trailingZeros++;
        }
        bodyBits_ = len * 8U - trailingZeros - 1U;
    }

    bool good() const noexcept { return good_; }
    size_t pos() const noexcept { return pos_; }
    size_t bodyBits() const noexcept { return bodyBits_; }

    uint32_t bit() noexcept {
        if (pos_ >= rbsp_.size() * 8U) {
            good_ = false;
            return 0;
        }
        const uint8_t byte = rbsp_[pos_ / 8U];
        const uint32_t shift = 7U - static_cast<uint32_t>(pos_ % 8U);
        pos_++;
        return (bits::u32(byte) >> shift) & 1U;
    }
    bool flag() noexcept { return bit() != 0U; }
    uint32_t u(uint32_t count) noexcept {
        uint32_t val = 0;
        for (uint32_t i = 0; i < count; i++) val = (val << 1U) | bit();
        return val;
    }
    void skip(uint32_t count) noexcept {
        for (uint32_t i = 0; i < count; i++) bit();
    }
    uint32_t ue() noexcept {
        uint32_t zeros = 0;
        while (good_ && bit() == 0U) {
            zeros++;
            if (zeros > 31U) {
                good_ = false;
                return 0;
            }
        }
        if (!good_) return 0;
        return (1U << zeros) - 1U + u(zeros);
    }
    int64_t se() noexcept {
        const int64_t coded = ue();
        return (coded % 2 != 0) ? (coded + 1) / 2 : -(coded / 2);
    }

  private:
    const std::vector<uint8_t>& rbsp_;
    size_t pos_ = 0;
    size_t bodyBits_ = 0;
    bool good_ = true;
};

class RbspWriter {
  public:
    void bit(uint32_t v) {
        cur_ = bits::lowByte((bits::u32(cur_) << 1U) | (v & 1U));
        used_++;
        if (used_ == 8U) {
            bytes_.push_back(cur_);
            cur_ = 0;
            used_ = 0;
        }
    }
    void u(uint32_t count, uint32_t v) {
        for (uint32_t i = count; i-- > 0;) bit((v >> i) & 1U);
    }
    void ue(uint32_t v) {
        const uint32_t code = v + 1U;
        uint32_t len = 0;
        for (uint32_t t = code; t > 0U; t >>= 1U) len++;
        for (uint32_t i = 1U; i < len; i++) bit(0U);
        u(len, code);
    }
    void copyFrom(const std::vector<uint8_t>& rbsp, size_t startBit, size_t endBit) {
        for (size_t b = startBit; b < endBit; b++) {
            const uint8_t byte = rbsp[b / 8U];
            const uint32_t shift = 7U - static_cast<uint32_t>(b % 8U);
            bit((bits::u32(byte) >> shift) & 1U);
        }
    }
    std::vector<uint8_t> finish() {
        bit(1U);
        while (used_ != 0U) bit(0U);
        return bytes_;
    }

  private:
    std::vector<uint8_t> bytes_;
    uint8_t cur_ = 0;
    uint32_t used_ = 0;
};

bool hasH264ChromaFormat(uint32_t profile) noexcept {
    constexpr std::array<uint32_t, 13> PROFILES = {100, 110, 122, 244, 44,  83, 86,
                                                   118, 128, 138, 139, 134, 135};
    return std::find(PROFILES.begin(), PROFILES.end(), profile) != PROFILES.end();
}

void skipH264ScalingList(RbspReader& r, uint32_t size) noexcept {
    int64_t last = 8;
    int64_t next = 8;
    for (uint32_t i = 0; i < size && r.good(); i++) {
        if (next != 0) next = (last + r.se() + 256) % 256;
        if (next != 0) last = next;
    }
}

void skipH264Hrd(RbspReader& r) noexcept {
    const uint32_t cpbMinus1 = r.ue();
    if (!r.good() || cpbMinus1 > 31U) return;
    r.skip(8U);
    for (uint32_t i = 0; i <= cpbMinus1 && r.good(); i++) {
        r.ue();
        r.ue();
        r.skip(1U);
    }
    r.skip(20U);
}

// Rewrites an H.264 SPS NAL payload (including its 1-byte NAL header) to guarantee
// BT.709 limited-range VUI signal description and zero-reorder bitstream restrictions.
std::optional<std::vector<uint8_t>> patchH264Sps(Bytes payload) {
    if (payload.size() < 4U) return std::nullopt;
    const std::vector<uint8_t> rbsp = stripEmulationPrevention(payload.subspan(1U));
    RbspReader r(rbsp);
    if (!r.good()) return std::nullopt;

    const uint32_t profile = r.u(8U);
    r.skip(16U);
    r.ue();
    if (hasH264ChromaFormat(profile)) {
        const uint32_t chroma = r.ue();
        if (chroma == 3U) r.skip(1U);
        r.ue();
        r.ue();
        r.skip(1U);
        if (r.flag()) {
            const uint32_t lists = (chroma == 3U) ? 12U : 8U;
            for (uint32_t i = 0; i < lists; i++) {
                if (r.flag()) skipH264ScalingList(r, i < 6U ? 16U : 64U);
            }
        }
    }
    r.ue();
    const uint32_t pocType = r.ue();
    if (pocType == 0U) {
        r.ue();
    } else if (pocType == 1U) {
        r.skip(1U);
        r.se();
        r.se();
        const uint32_t count = r.ue();
        if (count > 255U) return std::nullopt;
        for (uint32_t i = 0; i < count; i++) r.se();
    }
    const uint32_t maxRefFrames = r.ue();
    r.skip(1U);
    r.ue();
    r.ue();
    if (!r.flag()) r.skip(1U);
    r.skip(1U);
    if (r.flag()) {
        for (int i = 0; i < 4; i++) r.ue();
    }
    const size_t vuiFlagBit = r.pos();
    const bool hasVui = r.flag();
    if (!r.good()) return std::nullopt;

    RbspWriter w;
    w.copyFrom(rbsp, 0U, vuiFlagBit);
    w.bit(1U); // vui_parameters_present_flag = 1

    if (!hasVui) {
        w.bit(0U);   // aspect_ratio_info_present_flag
        w.bit(0U);   // overscan_info_present_flag
        w.bit(1U);   // video_signal_type_present_flag
        w.u(3U, 5U); // video_format = unspecified
        w.bit(0U);   // video_full_range_flag = limited
        w.bit(1U);   // colour_description_present_flag
        w.u(8U, 1U); // BT.709 primaries
        w.u(8U, 1U); // BT.709 transfer
        w.u(8U, 1U); // BT.709 matrix
        w.bit(0U);   // chroma_loc_info_present_flag
        w.bit(0U);   // timing_info_present_flag
        w.bit(0U);   // nal_hrd_parameters_present_flag
        w.bit(0U);   // vcl_hrd_parameters_present_flag
        w.bit(0U);   // pic_struct_present_flag
    } else {
        const size_t vuiStart = r.pos();
        // Copy aspect_ratio + overscan verbatim.
        if (r.flag() && r.u(8U) == 255U) r.skip(32U);
        if (r.flag()) r.skip(1U);
        const size_t videoSigStart = r.pos();
        const bool hasVideoSig = r.flag();
        if (hasVideoSig) {
            r.skip(4U);
            if (r.flag()) r.skip(24U);
        }
        const size_t afterVideoSig = r.pos();
        if (r.flag()) {
            r.ue();
            r.ue();
        }
        if (r.flag()) r.skip(65U);
        const bool nalHrd = r.flag();
        if (nalHrd) skipH264Hrd(r);
        const bool vclHrd = r.flag();
        if (vclHrd) skipH264Hrd(r);
        if (nalHrd || vclHrd) r.skip(1U);
        r.skip(1U); // pic_struct_present_flag
        const size_t restrictionFlagBit = r.pos();
        if (!r.good()) return std::nullopt;

        w.copyFrom(rbsp, vuiStart, videoSigStart);
        // Always normalize video_signal_type to BT.709 limited range (16..235)
        // regardless of whether an encoder omitted VUI or emitted BT.601/full-range.
        w.bit(1U);
        w.u(3U, 5U);
        w.bit(0U);
        w.bit(1U);
        w.u(8U, 1U);
        w.u(8U, 1U);
        w.u(8U, 1U);
        w.copyFrom(rbsp, afterVideoSig, restrictionFlagBit);
    }

    // bitstream_restriction_flag = 1 with zero reorder and buffering <= maxRefFrames.
    w.bit(1U);
    w.bit(1U); // motion_vectors_over_pic_boundaries_flag
    w.ue(0U);  // max_bytes_per_pic_denom
    w.ue(0U);  // max_bits_per_mb_denom
    w.ue(16U); // log2_max_mv_length_horizontal
    w.ue(16U); // log2_max_mv_length_vertical
    w.ue(0U);  // max_num_reorder_frames = 0
    w.ue(maxRefFrames);

    std::vector<uint8_t> out;
    out.push_back(payload[0]);
    appendWithEmulationPrevention(w.finish(), out);
    return out;
}

void skipHevcProfileTierLevel(RbspReader& r, uint32_t maxSubLayersMinus1) noexcept {
    r.skip(88U + 8U);
    if (maxSubLayersMinus1 == 0U) return;
    std::array<bool, 8> subProfile{};
    std::array<bool, 8> subLevel{};
    for (uint32_t i = 0; i < 8U; i++) {
        subProfile[i] = r.flag() && i < maxSubLayersMinus1;
        subLevel[i] = r.flag() && i < maxSubLayersMinus1;
    }
    for (uint32_t i = 0; i < maxSubLayersMinus1; i++) {
        if (subProfile[i]) r.skip(88U);
        if (subLevel[i]) r.skip(8U);
    }
}

// Rewrites an HEVC SPS NAL payload so sps_max_num_reorder_pics == 0 for every sub-layer.
std::optional<std::vector<uint8_t>> patchHevcSps(Bytes payload) {
    if (payload.size() < 4U) return std::nullopt;
    const std::vector<uint8_t> rbsp = stripEmulationPrevention(payload.subspan(2U));
    RbspReader r(rbsp);
    if (!r.good()) return std::nullopt;

    r.skip(4U);
    const uint32_t maxSubLayersMinus1 = r.u(3U);
    if (maxSubLayersMinus1 > 6U) return std::nullopt;
    r.skip(1U);
    skipHevcProfileTierLevel(r, maxSubLayersMinus1);
    r.ue();
    if (r.ue() == 3U) r.skip(1U);
    r.ue();
    r.ue();
    if (r.flag()) {
        for (int i = 0; i < 4; i++) r.ue();
    }
    r.ue();
    r.ue();
    r.ue();

    const size_t orderingFlagBit = r.pos();
    const bool orderingAll = r.flag();
    const uint32_t count = orderingAll ? (maxSubLayersMinus1 + 1U) : 1U;
    std::array<uint32_t, 8> decPicBuffering{};
    for (uint32_t i = 0; i < count; i++) {
        decPicBuffering[i] = r.ue();
        r.ue(); // original max_num_reorder_pics
        r.ue(); // original max_latency_increase_plus1
    }
    const size_t tailStart = r.pos();
    if (!r.good() || tailStart > r.bodyBits()) return std::nullopt;

    RbspWriter w;
    w.copyFrom(rbsp, 0U, orderingFlagBit);
    w.bit(orderingAll ? 1U : 0U);
    for (uint32_t i = 0; i < count; i++) {
        w.ue(decPicBuffering[i]);
        w.ue(0U); // sps_max_num_reorder_pics = 0
        w.ue(0U); // sps_max_latency_increase_plus1 = 0
    }
    w.copyFrom(rbsp, tailStart, r.bodyBits());

    std::vector<uint8_t> out;
    out.push_back(payload[0]);
    out.push_back(payload[1]);
    appendWithEmulationPrevention(w.finish(), out);
    return out;
}

} // namespace

void stripFillerNalus(VideoCodec codec, std::span<const uint8_t> annexB,
                      std::vector<uint8_t>& out) {
    out.clear();
    size_t cursor = 0;
    WinNalSlice nal;
    while (nextNal(annexB, cursor, nal)) {
        const Bytes payload = annexB.subspan(nal.payloadOffset, nal.payloadSize);
        if (isFillerNal(codec, payload)) continue;
        const Bytes whole =
            annexB.subspan(nal.startCodeOffset, nal.startCodeSize + nal.payloadSize);
        out.insert(out.end(), whole.begin(), whole.end());
    }
}

std::span<const uint8_t>
sanitizeWindowsAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                      ColorProfile colorProfile,
                      std::optional<Hdr10MasteringMetadata> hdr10Metadata) {
    out.clear();
    if (annexB.empty()) return out;

    if (codec == VideoCodec::Hevc && colorProfile == ColorProfile::Hdr10PqBt2020Limited) {
        NormalizeOptions opts{};
        opts.codec = VideoCodec::Hevc;
        opts.inputFormat = BitstreamFormat::AnnexB;
        opts.stripAudAndFiller = true;
        opts.patchSps = true;
        opts.colorProfile = ColorProfile::Hdr10PqBt2020Limited;
        opts.hdr10Metadata = hdr10Metadata;
        if (normalizeAccessUnit(annexB, opts, out) && !out.empty()) { return out; }
        out.clear();
    }

    size_t cursor = 0;
    WinNalSlice nal;
    bool anyNal = false;
    while (nextNal(annexB, cursor, nal)) {
        anyNal = true;
        const Bytes payload = annexB.subspan(nal.payloadOffset, nal.payloadSize);
        if (isFillerNal(codec, payload)) continue;

        // Always normalize base-layer SPS NALUs so BT.709 limited-range VUI and
        // zero-reorder restrictions are guaranteed even when an MFT already
        // emitted SaysNone with missing or BT.601/full-range colour metadata.
        if (isSpsNal(codec, payload)) {
            const std::optional<std::vector<uint8_t>> patched =
                codec == VideoCodec::H264 ? patchH264Sps(payload) : patchHevcSps(payload);
            if (patched) {
                out.insert(out.end(), {0U, 0U, 0U, 1U});
                out.insert(out.end(), patched->begin(), patched->end());
                continue;
            }
        }
        const Bytes whole =
            annexB.subspan(nal.startCodeOffset, nal.startCodeSize + nal.payloadSize);
        out.insert(out.end(), whole.begin(), whole.end());
    }
    if (!anyNal) { out.assign(annexB.begin(), annexB.end()); }
    return out;
}

} // namespace satellite::screen
