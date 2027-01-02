// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_headers.h"

#include "core/bits.h"
#include "core/screen/bitstream_vui.h"
#include "core/screen/bitstream_vui_internal.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace satellite::screen {

namespace {

using Unit = std::span<const uint8_t>;

enum class UnitKind : uint8_t { Other, ParameterSet, Picture };

UnitKind kindOfH264(Unit unit) noexcept {
    const uint8_t type = detail::h264NalType(unit);
    if (type == H264_NAL_SPS) return UnitKind::ParameterSet;
    return (type >= 1U && type <= 5U) ? UnitKind::Picture : UnitKind::Other;
}

UnitKind kindOfHevc(Unit unit) noexcept {
    const uint32_t type = (bits::u32(unit[0]) >> 1U) & 0x3FU;
    const uint32_t layerHigh = bits::u32(unit[0]) & 1U;
    const uint32_t layerLow = (unit.size() > 1U) ? (bits::u32(unit[1]) >> 3U) : 0U;
    if (layerHigh != 0U || layerLow != 0U) return UnitKind::Other;
    if (type == HEVC_NAL_SPS) return UnitKind::ParameterSet;
    return (type < 32U) ? UnitKind::Picture : UnitKind::Other;
}

Unit trimTrailingZeros(Unit unit) noexcept {
    size_t len = unit.size();
    while (len > 0U && unit[len - 1U] == 0x00U) --len;
    return unit.first(len);
}

Reordering inspectH264Unit(Unit unit) noexcept {
    H264SpsInfo info{};
    if (!inspectH264Sps(trimTrailingZeros(unit), info)) return Reordering::Malformed;
    if (!info.vuiPresent || !info.bitstreamRestrictionPresent) return Reordering::NotSaid;
    if (info.maxNumReorderFrames != 0U) return Reordering::Allowed;
    return (info.maxDecFrameBuffering > info.maxRefFrames) ? Reordering::HoldsPictures
                                                           : Reordering::SaysNone;
}

Reordering inspectHevcUnit(Unit unit) noexcept {
    HevcSpsInfo info{};
    if (!inspectHevcSps(trimTrailingZeros(unit), info)) return Reordering::Malformed;
    return info.allLayersZeroReorder ? Reordering::SaysNone : Reordering::Allowed;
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
    size_t pos = 0U;
    NalSlice slice{};
    while (detail::nextAnnexBNalSlice(keyframe, pos, slice)) {
        const Unit unit = keyframe.subspan(slice.payloadOffset, slice.payloadSize);
        const UnitKind kind = hevc ? kindOfHevc(unit) : kindOfH264(unit);
        if (kind == UnitKind::Picture) break;
        if (kind == UnitKind::Other) continue;
        out = hevc ? inspectHevcUnit(unit) : inspectH264Unit(unit);
        if (out != Reordering::SaysNone) break;
    }
    return out;
}

} // namespace satellite::screen
