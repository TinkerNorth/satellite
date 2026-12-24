// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_headers.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

namespace satellite::screen {

namespace {

using Unit = std::span<const uint8_t>;

constexpr std::array<uint8_t, 3> START_CODE = {0, 0, 1};

// Takes the first NAL unit off an Annex B stream. Zeros behind it stay with it: a set
// ends at its stop bit, which nothing here reads as far as.
std::optional<Unit> nextUnit(Unit& stream) noexcept {
    const auto start =
        std::search(stream.begin(), stream.end(), START_CODE.begin(), START_CODE.end());
    if (start == stream.end()) return std::nullopt;
    stream = stream.subspan(static_cast<size_t>(start - stream.begin()) + START_CODE.size());
    const auto end =
        std::search(stream.begin(), stream.end(), START_CODE.begin(), START_CODE.end());
    const Unit unit = stream.first(static_cast<size_t>(end - stream.begin()));
    stream = stream.subspan(unit.size());
    return unit;
}

// The bits of a NAL unit without its emulation prevention bytes. Reading past the
// end gives zeros and is remembered.
class BitReader {
  public:
    explicit BitReader(Unit unit) noexcept : unit_(unit) {}

    bool good() const noexcept { return good_; }
    bool flag() noexcept { return u(1) != 0; }
    void skip(uint32_t bits) noexcept {
        for (uint32_t i = 0; i < bits; i++) bit();
    }
    uint32_t u(uint32_t bits) noexcept {
        uint32_t value = 0;
        for (uint32_t i = 0; i < bits; i++) value = value * 2 + bit();
        return value;
    }
    uint32_t ue() noexcept {
        constexpr uint32_t MOST_ZEROS = 31;
        uint32_t zeros = 0;
        while (good_ && bit() == 0) zeros++;
        if (zeros > MOST_ZEROS) good_ = false;
        if (!good_) return 0;
        return (1U << zeros) - 1 + u(zeros);
    }
    // One that no set may have above `most`, because something is read that often.
    uint32_t ueUpTo(uint32_t most) noexcept {
        const uint32_t value = ue();
        if (value > most) good_ = false;
        return good_ ? value : 0;
    }
    int64_t se() noexcept {
        const int64_t coded = ue();
        return coded % 2 != 0 ? (coded + 1) / 2 : -(coded / 2);
    }

  private:
    uint32_t bit() noexcept {
        if (left_ == 0 && !nextByte()) {
            good_ = false;
            return 0;
        }
        left_--;
        return (bits::u32(byte_) >> left_) & 1U;
    }
    bool nextByte() noexcept {
        constexpr uint8_t ESCAPE = 3;
        if (zeros_ == 2 && at_ < unit_.size() && unit_[at_] == ESCAPE) {
            at_++;
            zeros_ = 0;
        }
        if (at_ == unit_.size()) return false;
        byte_ = unit_[at_++];
        zeros_ = byte_ == 0 ? std::min(zeros_ + 1, 2U) : 0;
        left_ = 8;
        return true;
    }

    Unit unit_;
    size_t at_ = 0;
    uint32_t zeros_ = 0;
    uint32_t left_ = 0;
    uint8_t byte_ = 0;
    bool good_ = true;
};

// ---- H.264, 7.3.2.1.1 and E.1 -----------------------------------------------------

void skipScalingList(BitReader& in, uint32_t size) noexcept {
    int64_t last = 8;
    int64_t next = 8;
    for (uint32_t i = 0; i < size && in.good(); i++) {
        if (next != 0) next = (last + in.se() + 256) % 256;
        if (next != 0) last = next;
    }
}

bool hasChromaFormat(uint32_t profile) noexcept {
    constexpr std::array<uint32_t, 13> PROFILES = {100, 110, 122, 244, 44,  83, 86,
                                                   118, 128, 138, 139, 134, 135};
    return std::find(PROFILES.begin(), PROFILES.end(), profile) != PROFILES.end();
}

void skipFormat(BitReader& in) noexcept {
    constexpr uint32_t CHROMA_444 = 3;
    const uint32_t chroma = in.ue();
    if (chroma == CHROMA_444) in.skip(1);
    in.ue();
    in.ue();
    in.skip(1);
    if (!in.flag()) return;
    const uint32_t lists = chroma == CHROMA_444 ? 12 : 8;
    for (uint32_t i = 0; i < lists; i++) {
        if (in.flag()) skipScalingList(in, i < 6 ? 16 : 64);
    }
}

void skipOrderCount(BitReader& in) noexcept {
    const uint32_t type = in.ue();
    if (type == 0) in.ue();
    if (type != 1) return;
    in.skip(1);
    in.se();
    in.se();
    const uint32_t frames = in.ueUpTo(255);
    for (uint32_t i = 0; i < frames; i++) in.se();
}

void skipHrd(BitReader& in) noexcept {
    const uint32_t schedules = in.ueUpTo(31) + 1;
    in.skip(8);
    for (uint32_t i = 0; i < schedules; i++) {
        in.ue();
        in.ue();
        in.skip(1);
    }
    in.skip(20);
}

// Everything of the usability information in front of its last part.
void skipToRestrictions(BitReader& in) noexcept {
    constexpr uint32_t ASPECT_IN_FULL = 255;
    if (in.flag() && in.u(8) == ASPECT_IN_FULL) in.skip(32);
    if (in.flag()) in.skip(1);
    if (in.flag()) {
        in.skip(4);
        if (in.flag()) in.skip(24);
    }
    if (in.flag()) {
        in.ue();
        in.ue();
    }
    if (in.flag()) in.skip(65);
    const bool nal = in.flag();
    if (nal) skipHrd(in);
    const bool vcl = in.flag();
    if (vcl) skipHrd(in);
    if (nal || vcl) in.skip(1);
    in.skip(1);
}

Reordering readH264(Unit unit) noexcept {
    BitReader in(unit.subspan(1));
    const uint32_t profile = in.u(8);
    in.skip(16);
    in.ue();
    if (hasChromaFormat(profile)) skipFormat(in);
    in.ue();
    skipOrderCount(in);
    const uint32_t referenceFrames = in.ue();
    in.skip(1);
    in.ue();
    in.ue();
    if (!in.flag()) in.skip(1);
    in.skip(1);
    if (in.flag()) {
        for (int side = 0; side < 4; side++) in.ue();
    }
    bool said = in.flag();
    if (said) {
        skipToRestrictions(in);
        said = in.flag();
    }
    if (!in.good()) return Reordering::Malformed;
    if (!said) return Reordering::NotSaid;
    in.skip(1);
    for (int limit = 0; limit < 4; limit++) in.ue();
    const uint32_t reordered = in.ue();
    const uint32_t buffered = in.ue();
    if (!in.good()) return Reordering::Malformed;
    if (reordered != 0) return Reordering::Allowed;
    return buffered > referenceFrames ? Reordering::HoldsPictures : Reordering::SaysNone;
}

// ---- HEVC, 7.3.2.2.1 and 7.3.3 -------------------------------------------------------

void skipProfiles(BitReader& in, uint32_t above) noexcept {
    constexpr uint32_t PROFILE_BITS = 88;
    constexpr uint32_t LEVEL_BITS = 8;
    in.skip(PROFILE_BITS + LEVEL_BITS);
    if (above == 0) return;
    std::array<bool, 8> profile{};
    std::array<bool, 8> level{};
    for (uint32_t i = 0; i < 8; i++) {
        // What stands for the sub-layers there are not is reserved.
        profile[i] = in.flag() && i < above;
        level[i] = in.flag() && i < above;
    }
    for (uint32_t i = 0; i < above; i++) {
        if (profile[i]) in.skip(PROFILE_BITS);
        if (level[i]) in.skip(LEVEL_BITS);
    }
}

Reordering readHevc(Unit unit) noexcept {
    constexpr uint32_t CHROMA_444 = 3;
    constexpr uint32_t MOST_ABOVE = 6;
    if (unit.size() < 2) return Reordering::Malformed;
    BitReader in(unit.subspan(2));
    in.skip(4);
    const uint32_t above = in.u(3); // sub-layers over the first
    if (above > MOST_ABOVE) return Reordering::Malformed;
    in.skip(1);
    skipProfiles(in, above);
    in.ue();
    if (in.ue() == CHROMA_444) in.skip(1);
    in.ue();
    in.ue();
    if (in.flag()) {
        for (int side = 0; side < 4; side++) in.ue();
    }
    for (int field = 0; field < 3; field++) in.ue();
    const uint32_t named = in.flag() ? above + 1 : 1; // or the highest, for all of them
    bool allowed = false;
    for (uint32_t i = 0; i < named; i++) {
        in.ue();
        if (in.ue() != 0) allowed = true;
        in.ue();
    }
    if (!in.good()) return Reordering::Malformed;
    return allowed ? Reordering::Allowed : Reordering::SaysNone;
}

enum class UnitKind : uint8_t { Other, ParameterSet, Picture };

UnitKind kindOfH264(Unit unit) noexcept {
    const uint32_t type = bits::u32(unit[0]) & 0x1FU;
    if (type == 7) return UnitKind::ParameterSet;
    return type >= 1 && type <= 5 ? UnitKind::Picture : UnitKind::Other;
}

UnitKind kindOfHevc(Unit unit) noexcept {
    const uint32_t type = (bits::u32(unit[0]) >> 1U) & 0x3FU;
    const uint32_t layerHigh = bits::u32(unit[0]) & 1U;
    const uint32_t layerLow = unit.size() > 1 ? bits::u32(unit[1]) >> 3U : 0U;
    if (layerHigh != 0 || layerLow != 0) return UnitKind::Other;
    if (type == 33) return UnitKind::ParameterSet;
    return type < 32 ? UnitKind::Picture : UnitKind::Other;
}

} // namespace

const char* reorderingName(Reordering found) noexcept {
    switch (found) {
    case Reordering::SaysNone:
        return "says that nothing is reordered";
    case Reordering::NoParameterSet:
        return "no sequence parameter set in front of the picture";
    case Reordering::Malformed:
        return "a sequence parameter set that cannot be read";
    case Reordering::NotSaid:
        return "no bitstream restrictions";
    case Reordering::Allowed:
        return "pictures may be reordered";
    case Reordering::HoldsPictures:
        return "more pictures buffered than referred to";
    }
    return "";
}

Reordering whatReordering(VideoCodec codec, std::span<const uint8_t> keyframe) noexcept {
    const bool hevc = codec == VideoCodec::Hevc;
    Reordering out = Reordering::NoParameterSet;
    while (const std::optional<Unit> unit = nextUnit(keyframe)) {
        if (unit->empty()) continue;
        const UnitKind kind = hevc ? kindOfHevc(*unit) : kindOfH264(*unit);
        if (kind == UnitKind::Picture) break;
        if (kind == UnitKind::Other) continue;
        out = hevc ? readHevc(*unit) : readH264(*unit);
        if (out != Reordering::SaysNone) break;
    }
    return out;
}

} // namespace satellite::screen
