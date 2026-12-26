// SPDX-License-Identifier: LGPL-3.0-or-later

// Whether a keyframe says in its own headers that no picture is reordered, as the
// contract asks of every stream ("Frames, shards and parity"). A decoder that is not
// told holds pictures back. For the tests of the picture adapters and for one that
// has to look at what its encoder wrote; the lane itself never reads a picture.
#pragma once

#include "core/screen/stream_params.h"

#include <cstdint>
#include <span>

namespace satellite::screen {

enum class Reordering : uint8_t {
    SaysNone,       // what the contract asks for
    NoParameterSet, // no sequence parameter set in front of the picture
    Malformed,      // a set that ends early, or holds what no set may
    NotSaid,        // H.264: no bitstream restrictions, so a decoder assumes the most
    Allowed,        // more than 0 pictures may be reordered
    HoldsPictures,  // H.264: more pictures are buffered than are referred to
};
const char* reorderingName(Reordering found) noexcept;

// `keyframe`: one Annex B access unit. Of several parameter sets, the first that does
// not say it. An HEVC set must say it for every temporal sub-layer it names.
Reordering whatReordering(VideoCodec codec, std::span<const uint8_t> keyframe) noexcept;

} // namespace satellite::screen
