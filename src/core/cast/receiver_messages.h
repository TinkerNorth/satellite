// SPDX-License-Identifier: LGPL-3.0-or-later

// What this PC and the Dish receiver say to each other, once it runs on a Cast device
// (dish-chromecast's README, "Custom Cast protocol"). The receiver offers to take the
// picture and the PC answers; a stream has a name the receiver gives it.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace satellite::cast {

// The oldest version of the protocol this PC speaks. A receiver that names none is older.
inline constexpr int64_t LEAST_PROTOCOL = 1;

// One way to reach the other end of a stream, as WebRTC writes it.
struct IceCandidate {
    std::string text; // empty: there are no more
    std::optional<std::string> mid;
    std::optional<uint16_t> line;
    bool operator==(const IceCandidate&) const = default;
};

// ---- Said ---------------------------------------------------------------------------

std::string statusRequest(uint32_t requestId);
std::string startRequest(uint32_t requestId, bool sound);
std::string answerRequest(uint32_t requestId, std::string_view stream, std::string_view sdp);
std::string candidateNotice(std::string_view stream, const IceCandidate& candidate);
std::string figuresRequest(uint32_t requestId);
// `failed`: this PC could not go on, and the TV may say so.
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

struct ReceiverSaid {
    // Of the request it answers; nothing for what the receiver says by itself.
    std::optional<uint32_t> requestId;
    std::variant<ReceiverStatus, StreamOffer, StreamCandidate, StreamFigures, ReceiverFault> what;
};
// Nothing for what this PC does not act on, or cannot read.
std::optional<ReceiverSaid> readReceiverSaid(const std::string& text);

} // namespace satellite::cast
