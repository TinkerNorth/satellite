// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_bitstream.h"

#include "core/screen/bitstream_vui_internal.h"

#include <cstddef>

namespace satellite::screen {

void stripFillerNalus(VideoCodec codec, std::span<const uint8_t> annexB,
                      std::vector<uint8_t>& out) {
    out.clear();
    size_t pos = 0U;
    NalSlice slice{};
    while (detail::nextAnnexBNalSlice(annexB, pos, slice)) {
        const std::span<const uint8_t> payload =
            annexB.subspan(slice.payloadOffset, slice.payloadSize);
        if (detail::isFillerNal(codec, payload)) continue;
        const std::span<const uint8_t> whole =
            annexB.subspan(slice.startCodeOffset,
                           (slice.payloadOffset - slice.startCodeOffset) + slice.payloadSize);
        out.insert(out.end(), whole.begin(), whole.end());
    }
}

std::span<const uint8_t>
sanitizeWindowsAnnexB(VideoCodec codec, std::span<const uint8_t> annexB, std::vector<uint8_t>& out,
                      ColorProfile colorProfile,
                      std::optional<Hdr10MasteringMetadata> hdr10Metadata) {
    out.clear();
    if (annexB.empty()) return out;

    NormalizeOptions opts{};
    opts.codec = codec;
    opts.inputFormat = BitstreamFormat::AnnexB;
    opts.stripAudAndFiller = true;
    opts.patchSps = true;
    opts.colorProfile = colorProfile;
    opts.hdr10Metadata = hdr10Metadata;
    if (!normalizeAccessUnit(annexB, opts, out) || out.empty()) {
        size_t pos = 0U;
        NalSlice probe{};
        if (!detail::nextAnnexBNalSlice(annexB, pos, probe)) {
            out.assign(annexB.begin(), annexB.end());
        }
    }
    return out;
}

} // namespace satellite::screen
