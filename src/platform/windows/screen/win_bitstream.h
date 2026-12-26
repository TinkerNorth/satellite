// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows Annex-B bitstream sanitizer: strips filler NALUs and ensures every H.264
// or HEVC sequence parameter set advertises zero picture reordering and BT.709
// limited-range colour metadata. Kept platform-free so all CI lanes test it.
#pragma once

#include "core/screen/stream_params.h"

#include <cstdint>
#include <span>
#include <vector>

namespace satellite::screen {

void stripFillerNalus(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out);

std::span<const uint8_t> sanitizeWindowsAnnexB(VideoCodec codec, std::span<const uint8_t> annexB,
                                               std::vector<uint8_t>& out);

} // namespace satellite::screen
