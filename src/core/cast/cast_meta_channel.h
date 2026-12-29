// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure JSON codec for Cast WebRTC 'meta' DataChannel messages ("ping"/"pong"
// clock sync and "frame" draw/RTP timing). Keeps core/json.h out of src/app/.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::cast {

// If `payload` is a valid JSON object with `"t":"ping"`, returns the serialized
// `"t":"pong"` reply preserving `"id"` and `"t0"` and stamping `senderNowMs`.
// Otherwise returns std::nullopt.
std::optional<std::string> handleCastMetaInboundPing(std::string_view payload,
                                                     uint64_t senderNowMs);

// Encodes `{"t":"frame","drawMs":<drawMs>,"rtpTs":<rtpTimestamp>}` for the
// Cast receiver's live frame timing telemetry channel.
std::string encodeCastMetaFrameTiming(uint64_t drawMs, uint32_t rtpTimestamp);

} // namespace satellite::cast
