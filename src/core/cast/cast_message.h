// SPDX-License-Identifier: LGPL-3.0-or-later

// What travels on the TLS link to a Cast device (CASTV2): a length of four bytes, most
// significant first, and a protobuf message that says who speaks to whom, in which
// namespace, and what: text, which is JSON, or bytes.
#pragma once

#include "core/cast/proto_wire.h"

#include <cstddef>
#include <optional>
#include <string>
#include <variant>

namespace satellite::cast {

inline constexpr size_t FRAME_HEADER_SIZE = 4;
inline constexpr size_t MAX_MESSAGE_SIZE = 65536;

struct CastMessage {
    std::string source;
    std::string destination;
    std::string nameSpace;
    std::variant<std::string, Bytes> payload;

    const std::string* text() const noexcept { return std::get_if<std::string>(&payload); }
    const Bytes* binary() const noexcept { return std::get_if<Bytes>(&payload); }
    bool operator==(const CastMessage&) const = default;
};

Bytes encodeCastMessage(const CastMessage& message);
std::optional<CastMessage> decodeCastMessage(ByteView body);

// With its length in front; nothing for a message that is over the limit.
Bytes encodeFrame(const CastMessage& message);

// Cuts what a link receives into messages. It holds one frame at most, and room for a
// frame only as its bytes arrive, whatever length a peer names.
class FrameReader {
  public:
    // Takes from the front of `received` what the message under way needs. A message
    // when that completes one; nothing when `received` is used up, or when the peer
    // speaks something else, after which nothing more is taken.
    std::optional<CastMessage> next(ByteView& received);
    bool broken() const noexcept { return broken_; }

  private:
    bool fill(size_t size, ByteView& received);

    Bytes held_;
    bool broken_ = false;
};

} // namespace satellite::cast
