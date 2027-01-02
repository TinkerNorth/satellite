// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/cast_message.h"

#include "core/bits.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

namespace satellite::cast {

namespace {

// Chromium's cast_channel.proto, message CastMessage.
constexpr uint32_t PROTOCOL_VERSION = 1;
constexpr uint32_t SOURCE_ID = 2;
constexpr uint32_t DESTINATION_ID = 3;
constexpr uint32_t NAMESPACE = 4;
constexpr uint32_t PAYLOAD_TYPE = 5;
constexpr uint32_t PAYLOAD_UTF8 = 6;
constexpr uint32_t PAYLOAD_BINARY = 7;

constexpr uint32_t REQUIRED_FIELDS = 0x3E; // the bits of 1 to 5
constexpr uint64_t VERSION_1_0 = 0;
constexpr uint64_t NEWEST_VERSION = 3;
constexpr uint64_t PAYLOAD_IS_TEXT = 0;
constexpr uint64_t PAYLOAD_IS_BYTES = 1;

} // namespace

Bytes encodeCastMessage(const CastMessage& message) {
    const std::string* text = message.text();
    ProtoWriter out;
    out.number(PROTOCOL_VERSION, VERSION_1_0)
        .text(SOURCE_ID, message.source)
        .text(DESTINATION_ID, message.destination)
        .text(NAMESPACE, message.nameSpace)
        .number(PAYLOAD_TYPE, text != nullptr ? PAYLOAD_IS_TEXT : PAYLOAD_IS_BYTES);
    if (text != nullptr) return out.text(PAYLOAD_UTF8, *text).take();
    return out.bytes(PAYLOAD_BINARY, *message.binary()).take();
}

std::optional<CastMessage> decodeCastMessage(ByteView body) {
    CastMessage out;
    uint64_t version = 0;
    uint64_t payloadType = 0;
    ByteView text;
    ByteView binary;
    uint32_t seen = 0;

    ProtoReader in(body);
    bool good = true;
    while (const auto field = in.next()) {
        switch (field->number) {
        case PROTOCOL_VERSION:
            good = field->read(version) && version <= NEWEST_VERSION;
            break;
        case SOURCE_ID:
            good = field->read(out.source);
            break;
        case DESTINATION_ID:
            good = field->read(out.destination);
            break;
        case NAMESPACE:
            good = field->read(out.nameSpace);
            break;
        case PAYLOAD_TYPE:
            good = field->read(payloadType) && payloadType <= PAYLOAD_IS_BYTES;
            break;
        case PAYLOAD_UTF8:
            good = field->read(text);
            break;
        case PAYLOAD_BINARY:
            good = field->read(binary);
            break;
        default:
            continue; // a newer protocol's
        }
        if (!good) return std::nullopt;
        seen |= 1U << field->number;
    }
    if (!in.good() || (seen & REQUIRED_FIELDS) != REQUIRED_FIELDS) return std::nullopt;

    if (payloadType == PAYLOAD_IS_TEXT) {
        out.payload = std::string(text.begin(), text.end());
    } else {
        out.payload = Bytes(binary.begin(), binary.end());
    }
    return out;
}

Bytes encodeFrame(const CastMessage& message) {
    const Bytes body = encodeCastMessage(message);
    if (body.size() > MAX_MESSAGE_SIZE) return {};
    Bytes frame(FRAME_HEADER_SIZE + body.size());
    bits::storeBe32(frame.data(), static_cast<uint32_t>(body.size()));
    if (!body.empty()) std::memcpy(frame.data() + FRAME_HEADER_SIZE, body.data(), body.size());
    return frame;
}

// Whether `held_` has the `size` bytes it is to have.
bool FrameReader::fill(size_t size, ByteView& received) {
    const size_t taken = std::min(size - held_.size(), received.size());
    if (taken > 0U) {
        const size_t oldSize = held_.size();
        held_.resize(oldSize + taken);
        std::memcpy(held_.data() + oldSize, received.data(), taken);
        received = received.subspan(taken);
    }
    return held_.size() == size;
}

std::optional<CastMessage> FrameReader::next(ByteView& received) {
    if (broken_) return std::nullopt;
    if (held_.size() < FRAME_HEADER_SIZE && !fill(FRAME_HEADER_SIZE, received)) return std::nullopt;

    const size_t length = bits::loadBe32(held_.data());
    broken_ = length == 0 || length > MAX_MESSAGE_SIZE;
    if (broken_ || !fill(FRAME_HEADER_SIZE + length, received)) return std::nullopt;

    auto message = decodeCastMessage(ByteView(held_).subspan(FRAME_HEADER_SIZE));
    held_.clear();
    broken_ = !message.has_value();
    return message;
}

} // namespace satellite::cast
