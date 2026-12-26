// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows Annex-B bitstream sanitizer: strips filler NALUs and ensures every H.264
// or HEVC sequence parameter set advertises zero picture reordering and accurate
// limited-range colour metadata (BT.709 SDR or BT.2020 PQ HDR10 + Mastering Display
// & Content Light Level SEI 137/144). Kept platform-free so all CI lanes test it.
#pragma once

#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_params.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::screen {

void stripFillerNalus(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out);

std::span<const uint8_t>
sanitizeWindowsAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                      ColorProfile colorProfile = ColorProfile::SdrBt709Limited,
                      std::optional<Hdr10MasteringMetadata> hdr10Metadata = std::nullopt);

} // namespace satellite::screen
