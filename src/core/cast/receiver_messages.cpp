// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/receiver_messages.h"

#include "core/json.h"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <limits>
#include <utility>

namespace satellite::cast {

namespace {

// A word of the protocol, and the text for the log where it is a fault.
template <typename T> struct Word {
    std::string_view word;
    T value;
    const char* text = "";
};

constexpr Word<StreamStage> STAGES[] = {
    {"starting", StreamStage::Starting},
    {"live", StreamStage::Live},
    {"stalled", StreamStage::Stalled},
};

constexpr Word<StreamFault> STREAM_FAULTS[] = {
    {"unsupported", StreamFault::Unsupported, "the device cannot play it"},
    {"start-failed", StreamFault::StartFailed, "the receiver could not start it"},
    {"start-timeout", StreamFault::StartTimeout, "no picture came in time"},
    {"connection-failed", StreamFault::ConnectionFailed, "its connection failed"},
    {"stall-timeout", StreamFault::StallTimeout, "it stood still for too long"},
    {"decoder-failed", StreamFault::DecoderFailed, "the device's decoder failed"},
    {"sender-failed", StreamFault::SenderFailed, "this PC could not go on"},
    {"", StreamFault::Unknown, "for a reason this version does not know"},
};

constexpr Word<ReceiverFault> RECEIVER_FAULTS[] = {
    {"invalid-command", ReceiverFault::InvalidCommand, "it does not understand the request"},
    {"not-owner", ReceiverFault::NotOwner, "another sender's stream is on"},
    {"inactive-session", ReceiverFault::InactiveSession, "the stream is not on"},
    {"probe-busy", ReceiverFault::ProbeBusy, "it is busy testing the device"},
    {"probe-failed", ReceiverFault::ProbeFailed, "its test of the device failed"},
    {"unsupported", ReceiverFault::Unsupported, "the device cannot play the stream"},
    {"start-failed", ReceiverFault::StartFailed, "it could not start the stream"},
    {"engine-error", ReceiverFault::EngineError, "it refused what this PC answered"},
    {"", ReceiverFault::Unknown, "for a reason this version does not know"},
};

template <typename T, size_t N>
T valueOf(const Word<T> (&words)[N], std::string_view word, T otherwise) {
    const auto* const found = std::find_if(std::begin(words), std::end(words),
                                           [&](const Word<T>& one) { return one.word == word; });
    return found != std::end(words) ? found->value : otherwise;
}

template <typename T, size_t N> const char* textOf(const Word<T> (&words)[N], T value) noexcept {
    for (const Word<T>& one : words) {
        if (one.value == value) return one.text;
    }
    return "";
}

// ---- Reading ------------------------------------------------------------------------

template <typename T> std::optional<T> wholeNumber(const Json& object, const char* key) {
    uint64_t value = 0;
    if (!jsonTryU64(object, key, value) || value > std::numeric_limits<T>::max()) {
        return std::nullopt;
    }
    return static_cast<T>(value);
}

std::optional<double> number(const Json& object, const char* key) {
    double value = 0;
    if (!jsonTryNumber(object, key, value)) return std::nullopt;
    return value;
}

std::optional<std::string> text(const Json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end() || !found->is_string()) return std::nullopt;
    return found->get<std::string>();
}

// This PC numbers its requests, and the receiver hands the number back as the text it got.
std::optional<uint32_t> requestIdOf(const Json& said) {
    const std::string id = jsonStr(said, "requestId");
    uint32_t value = 0;
    const char* const end = id.data() + id.size();
    const auto [stop, fault] = std::from_chars(id.data(), end, value);
    if (fault != std::errc() || stop != end) return std::nullopt;
    return value;
}

ReceiverStatus readStatus(const Json& said) {
    ReceiverStatus out;
    out.protocol = jsonInt(said, "protocol");
    const Json display = jsonObject(said, "display");
    const uint32_t width = wholeNumber<uint32_t>(display, "width").value_or(0);
    const uint32_t height = wholeNumber<uint32_t>(display, "height").value_or(0);
    if (width > 0 && height > 0) {
        ReceiverStatus::Size sz{};
        sz.width = width;
        sz.height = height;
        sz.maxRefreshRateHz = wholeNumber<uint32_t>(display, "maxRefreshRateHz").value_or(0U);
        const auto hdrIt = display.find("hdrFormats");
        if (hdrIt != display.end() && hdrIt->is_array()) {
            for (const Json& fmt : *hdrIt) {
                if (!fmt.is_string()) continue;
                const auto& s = fmt.get_ref<const std::string&>();
                if (s == "hdr10") sz.hdr10 = true;
                if (s == "hlg") sz.hlg = true;
                if (s == "dv") sz.dv = true;
            }
        }
        out.display = sz;
    }

    const Json stream = jsonObject(said, "stream");
    if (!stream.empty()) {
        std::optional<StreamOverlayMode> overlayMode =
            parseStreamOverlayMode(jsonStr(stream, "overlayMode"));
        std::optional<screen::CaptureStrategy> strategy;
        const std::string stratText = jsonStr(stream, "captureStrategy");
        if (stratText == "mirror") strategy = screen::CaptureStrategy::Mirror;
        if (stratText == "virtual") strategy = screen::CaptureStrategy::Virtual;
        out.stream = {jsonStr(stream, "sessionId"),
                      valueOf(STAGES, jsonStr(stream, "stage"), StreamStage::Live), overlayMode,
                      strategy};
    }
    const Json failure = jsonObject(said, "streamFailure");
    if (!failure.empty()) {
        out.failure = {jsonStr(failure, "sessionId"),
                       valueOf(STREAM_FAULTS, jsonStr(failure, "reason"), StreamFault::Unknown)};
    }
    return out;
}

std::optional<StreamOffer> readOffer(const Json& said) {
    StreamOffer out{jsonStr(said, "sessionId"), jsonStr(said, "sdp")};
    if (out.stream.empty() || out.sdp.empty()) return std::nullopt;
    return out;
}

std::optional<StreamCandidate> readCandidate(const Json& said) {
    const auto candidate = said.find("candidate");
    StreamCandidate out{jsonStr(said, "sessionId"),
                        {jsonStr(said, "candidate"), text(said, "sdpMid"),
                         wholeNumber<uint16_t>(said, "sdpMLineIndex")}};
    const bool isOne = candidate != said.end() && (candidate->is_string() || candidate->is_null());
    if (out.stream.empty() || !isOne) return std::nullopt;
    return out;
}

StreamFigures readFigures(const Json& said) {
    const Json metrics = jsonObject(said, "metrics");
    return {number(metrics, "fps"),
            number(metrics, "decodeMs"),
            number(metrics, "jbDelayMs"),
            number(metrics, "rttMs"),
            wholeNumber<uint64_t>(metrics, "framesDropped"),
            wholeNumber<uint32_t>(metrics, "frameWidth"),
            wholeNumber<uint32_t>(metrics, "frameHeight"),
            jsonStr(metrics, "codec"),
            wholeNumber<uint64_t>(metrics, "framesDecoded")};
}

template <typename What>
std::optional<ReceiverSaid> toldOf(const Json& said, std::optional<What> what) {
    if (!what) return std::nullopt;
    return ReceiverSaid{requestIdOf(said), std::move(*what)};
}

} // namespace

std::optional<StreamOverlayMode> parseStreamOverlayMode(std::string_view text) noexcept {
    if (text == "off") return StreamOverlayMode::Off;
    if (text == "intro") return StreamOverlayMode::Intro;
    if (text == "pinned") return StreamOverlayMode::Pinned;
    return std::nullopt;
}

const char* streamFaultText(StreamFault fault) noexcept { return textOf(STREAM_FAULTS, fault); }

const char* receiverFaultText(ReceiverFault fault) noexcept {
    return textOf(RECEIVER_FAULTS, fault);
}

std::optional<ReceiverSaid> readReceiverSaid(const std::string& textSaid) {
    Json said;
    if (!jsonParse(textSaid, said) || !said.is_object()) return std::nullopt;
    const std::string type = jsonStr(said, "type");
    if (type == "STATUS") return ReceiverSaid{requestIdOf(said), readStatus(said)};
    if (type == "STREAM_OFFER") return toldOf(said, readOffer(said));
    if (type == "STREAM_ICE") return toldOf(said, readCandidate(said));
    if (type == "STREAM_METRICS") return ReceiverSaid{requestIdOf(said), readFigures(said)};
    if (type == "RECEIVER_LEAVE") {
        return ReceiverSaid{requestIdOf(said), ReceiverLeave{jsonStr(said, "sessionId")}};
    }
    if (type == "ERROR") {
        return ReceiverSaid{requestIdOf(said), valueOf(RECEIVER_FAULTS, jsonStr(said, "code"),
                                                       ReceiverFault::Unknown)};
    }
    return std::nullopt;
}

// ---- Writing ------------------------------------------------------------------------

std::string statusRequest(uint32_t requestId) {
    return jsonDump({{"type", "PING"}, {"requestId", std::to_string(requestId)}});
}

std::string appPrepareRequest(uint32_t requestId, const LaunchAppInfo& app) {
    JsonOut out = {
        {"type", "APP_PREPARE"}, {"title", app.title}, {"requestId", std::to_string(requestId)}};
    if (!app.subtitle.empty()) out["subtitle"] = app.subtitle;
    if (!app.badge.empty()) out["badge"] = app.badge;
    if (!app.artDataUrl.empty()) out["artDataUrl"] = app.artDataUrl;
    return jsonDump(out);
}

// `frameKeepalive` promises a new frame at least once a second, also of a still picture, so
// that the TV can tell a still picture from a sender that has stopped.
std::string startRequest(uint32_t requestId, bool sound, StreamOverlayMode overlay,
                         std::optional<screen::CaptureStrategy> captureStrategy,
                         const std::optional<LaunchAppInfo>& app,
                         std::optional<uint32_t> viewerCount) {
    JsonOut out = {{"type", "STREAM_START"},
                   {"mode", "webrtc-media"},
                   {"audio", sound},
                   {"hintMs", 0},
                   {"overlay", streamOverlayModeName(overlay)},
                   {"videoSyncDelayMs", 0},
                   {"frameKeepalive", true},
                   {"requestId", std::to_string(requestId)}};
    if (captureStrategy) { out["captureStrategy"] = screen::captureStrategyName(*captureStrategy); }
    if (viewerCount && *viewerCount >= 1U && *viewerCount <= 16U) {
        out["viewerCount"] = *viewerCount;
    }
    if (app && !app->title.empty()) {
        JsonOut appObj = {{"title", app->title}};
        if (!app->subtitle.empty()) appObj["subtitle"] = app->subtitle;
        if (!app->badge.empty()) appObj["badge"] = app->badge;
        if (!app->artDataUrl.empty()) appObj["artDataUrl"] = app->artDataUrl;
        out["app"] = std::move(appObj);
    }
    return jsonDump(out);
}

std::string overlayRequest(uint32_t requestId, StreamOverlayMode overlay) {
    return jsonDump({{"type", "STREAM_OVERLAY"},
                     {"overlay", streamOverlayModeName(overlay)},
                     {"requestId", std::to_string(requestId)}});
}

std::string streamNoticeRequest(std::string_view kind, std::string_view label,
                                std::optional<uint32_t> viewerCount) {
    JsonOut out = {{"type", "STREAM_NOTICE"}, {"kind", std::string(kind)}};
    if (!label.empty()) {
        std::string safe;
        safe.reserve(std::min<size_t>(label.size(), 32U));
        for (const char ch : label) {
            if (static_cast<unsigned char>(ch) < 0x20U) continue;
            safe.push_back(ch);
            if (safe.size() == 32U) break;
        }
        if (!safe.empty()) out["label"] = std::move(safe);
    }
    if (viewerCount && *viewerCount >= 1U && *viewerCount <= 16U) {
        out["viewerCount"] = *viewerCount;
    }
    return jsonDump(out);
}

std::string answerRequest(uint32_t requestId, std::string_view stream, std::string_view sdp) {
    return jsonDump({{"type", "STREAM_ANSWER"},
                     {"sessionId", stream},
                     {"sdp", sdp},
                     {"requestId", std::to_string(requestId)}});
}

std::string candidateNotice(std::string_view stream, const IceCandidate& candidate) {
    JsonOut out = {{"type", "STREAM_ICE"},
                   {"sessionId", stream},
                   {"candidate", candidate.text},
                   {"sdpMid", nullptr},
                   {"sdpMLineIndex", nullptr}};
    if (candidate.mid) out["sdpMid"] = *candidate.mid;
    if (candidate.line) out["sdpMLineIndex"] = *candidate.line;
    return jsonDump(out);
}

std::string figuresRequest(uint32_t requestId) {
    return jsonDump({{"type", "STREAM_STATS"}, {"requestId", std::to_string(requestId)}});
}

std::string stopNotice(StopReason reason) {
    if (reason == StopReason::None) return jsonDump({{"type", "STOP"}});
    return jsonDump({{"type", "STOP"}, {"reason", stopReasonName(reason)}});
}

std::string stopNotice(bool failed) {
    return stopNotice(failed ? StopReason::Failed : StopReason::None);
}

} // namespace satellite::cast
