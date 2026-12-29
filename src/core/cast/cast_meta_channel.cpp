// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/cast_meta_channel.h"

#include "core/json.h"

namespace satellite::cast {

std::optional<std::string> handleCastMetaInboundPing(std::string_view payload,
                                                     uint64_t senderNowMs) {
    const auto parsed = Json::parse(payload, nullptr, false);
    if (!parsed.is_object() || jsonStr(parsed, "t") != "ping") { return std::nullopt; }
    JsonOut pong;
    pong["t"] = "pong";
    if (parsed.contains("id")) { pong["id"] = parsed["id"]; }
    if (parsed.contains("t0")) { pong["t0"] = parsed["t0"]; }
    pong["senderNowMs"] = senderNowMs;
    return pong.dump();
}

std::string encodeCastMetaFrameTiming(uint64_t drawMs, uint32_t rtpTimestamp) {
    JsonOut frameMsg;
    frameMsg["t"] = "frame";
    frameMsg["drawMs"] = drawMs;
    frameMsg["rtpTs"] = rtpTimestamp;
    return frameMsg.dump();
}

} // namespace satellite::cast
