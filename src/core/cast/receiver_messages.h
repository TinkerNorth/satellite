// SPDX-License-Identifier: LGPL-3.0-or-later

// What this PC and the Dish receiver say to each other, once it runs on a Cast device
// (dish-chromecast's README, "Custom Cast protocol"). The receiver offers to take the
// picture and the PC answers; a stream has a name the receiver gives it.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/stream_params.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace satellite::cast {

// The oldest version of the protocol this PC speaks. A receiver that names none is older.
inline constexpr int64_t LEAST_PROTOCOL = 1;

// Receiver Telemetry HUD display mode (dish-chromecast STREAM_START.overlay / STREAM_OVERLAY).
enum class StreamOverlayMode : uint8_t { Off, Intro, Pinned };

constexpr const char* streamOverlayModeName(StreamOverlayMode mode) noexcept {
    switch (mode) {
    case StreamOverlayMode::Off:
        return "off";
    case StreamOverlayMode::Intro:
        return "intro";
    case StreamOverlayMode::Pinned:
        return "pinned";
    }
    return "off";
}

std::optional<StreamOverlayMode> parseStreamOverlayMode(std::string_view text) noexcept;

// Clean vs failure stop reasons understood by the Dish Cast receiver (`STOP.reason`).
enum class StopReason : uint8_t {
    None,
    Stopped,
    AppExited,
    Closed,
    Failed,
};

constexpr const char* stopReasonName(StopReason reason) noexcept {
    switch (reason) {
    case StopReason::None:
        return "";
    case StopReason::Stopped:
        return "stopped";
    case StopReason::AppExited:
        return "appExited";
    case StopReason::Closed:
        return "closed";
    case StopReason::Failed:
        return "failed";
    }
    return "";
}

constexpr StopReason stopReasonFor(screen::EndReason reason) noexcept {
    switch (reason) {
    case screen::EndReason::CaptureFailed:
    case screen::EndReason::EncoderFailed:
    case screen::EndReason::ViewerLost:
    case screen::EndReason::ViewerFailed:
        return StopReason::Failed;
    case screen::EndReason::AppExited:
        return StopReason::AppExited;
    case screen::EndReason::Closed:
        return StopReason::Closed;
    case screen::EndReason::Stopped:
    case screen::EndReason::TakenOver:
    case screen::EndReason::DisabledByHost:
    case screen::EndReason::SessionClosed:
    case screen::EndReason::Shutdown:
    case screen::EndReason::Restarted:
    case screen::EndReason::LaunchFailed:
    case screen::EndReason::AdminStopped:
        return StopReason::Stopped;
    case screen::EndReason::None:
        break;
    }
    return StopReason::None;
}

// One way to reach the other end of a stream, as WebRTC writes it.
struct IceCandidate {
    std::string text; // empty: there are no more
    std::optional<std::string> mid;
    std::optional<uint16_t> line;
    bool operator==(const IceCandidate&) const = default;
};

// App presentation metadata for TV cold-start / game-switch cards (`APP_PREPARE` /
// `STREAM_START.app`).
struct LaunchAppInfo {
    std::string title;
    std::string subtitle;
    std::string badge;
    std::string artDataUrl; // included ONLY if raw image bytes <= 35 KiB
    bool operator==(const LaunchAppInfo&) const = default;
};

// ---- Said ---------------------------------------------------------------------------

std::string statusRequest(uint32_t requestId);
std::string appPrepareRequest(uint32_t requestId, const LaunchAppInfo& app);
std::string startRequest(uint32_t requestId, bool sound,
                         StreamOverlayMode overlay = StreamOverlayMode::Off,
                         std::optional<screen::CaptureStrategy> captureStrategy = std::nullopt,
                         const std::optional<LaunchAppInfo>& app = std::nullopt,
                         std::optional<uint32_t> viewerCount = std::nullopt);
std::string overlayRequest(uint32_t requestId, StreamOverlayMode overlay);
std::string streamNoticeRequest(std::string_view kind, std::string_view label = {},
                                std::optional<uint32_t> viewerCount = std::nullopt);
std::string answerRequest(uint32_t requestId, std::string_view stream, std::string_view sdp);
std::string candidateNotice(std::string_view stream, const IceCandidate& candidate);
std::string figuresRequest(uint32_t requestId);
// Tells the TV why the stream ends: clean reasons tear down quietly; `Failed` shows error.
std::string stopNotice(StopReason reason);
// Legacy convenience wrapper: `failed` -> `StopReason::Failed`, else `StopReason::None`.
std::string stopNotice(bool failed);

// ---- Heard --------------------------------------------------------------------------

enum class StreamStage : uint8_t { Starting, Live, Stalled };

enum class StreamFault : uint8_t {
    Unsupported,      // the device cannot play it
    StartFailed,      // or could not begin to
    StartTimeout,     // no picture came
    ConnectionFailed, // its way was cut
    StallTimeout,     // or dried up
    DecoderFailed,
    SenderFailed, // this PC said it could not go on
    Unknown,      // a newer receiver's reason
};
const char* streamFaultText(StreamFault fault) noexcept; // for the log

struct ReceiverStatus {
    struct Stream {
        std::string name;
        StreamStage stage = StreamStage::Starting;
        std::optional<StreamOverlayMode> overlayMode = std::nullopt;
        std::optional<screen::CaptureStrategy> captureStrategy = std::nullopt;
        bool operator==(const Stream&) const = default;
    };
    struct Failure {
        std::string stream;
        StreamFault fault = StreamFault::Unknown;
        bool operator==(const Failure&) const = default;
    };
    struct Size {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t maxRefreshRateHz = 0;
        bool hdr10 = false;
        bool hlg = false;
        bool dv = false;
        bool operator==(const Size&) const = default;
    };

    int64_t protocol = 0;
    std::optional<Size> display; // in physical pixels
    std::optional<Stream> stream;
    std::optional<Failure> failure; // of the last stream, until the next one starts
};

struct StreamOffer {
    std::string stream;
    std::string sdp;
};

struct StreamCandidate {
    std::string stream;
    IceCandidate candidate;
};

// How the picture does on the device; nothing where it cannot say.
struct StreamFigures {
    std::optional<double> framesPerSecond;
    std::optional<double> decodeMs;
    std::optional<double> bufferMs;
    std::optional<double> roundTripMs;
    std::optional<uint64_t> framesDropped;
    std::optional<uint32_t> width;
    std::optional<uint32_t> height;
    std::string codec;
    std::optional<uint64_t> framesDecoded;
    bool operator==(const StreamFigures&) const = default;
};

enum class ReceiverFault : uint8_t {
    InvalidCommand,
    NotOwner, // another sender's stream is on
    InactiveSession,
    ProbeBusy,
    ProbeFailed,
    Unsupported,
    StartFailed,
    EngineError,
    Unknown,
};
const char* receiverFaultText(ReceiverFault fault) noexcept; // for the log

struct ReceiverLeave {
    std::string stream;
    bool operator==(const ReceiverLeave&) const = default;
};

struct ReceiverSaid {
    // Of the request it answers; nothing for what the receiver says by itself.
    std::optional<uint32_t> requestId;
    std::variant<ReceiverStatus, StreamOffer, StreamCandidate, StreamFigures, ReceiverFault,
                 ReceiverLeave>
        what;
};
// Nothing for what this PC does not act on, or cannot read.
std::optional<ReceiverSaid> readReceiverSaid(const std::string& text);

} // namespace satellite::cast
