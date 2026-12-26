// SPDX-License-Identifier: LGPL-3.0-or-later

// As much of protobuf's wire format as the messages of a Cast device use
// (protobuf.dev, "Encoding"). What is read may come from anybody on the network.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::cast {

using Bytes = std::vector<uint8_t>;
using ByteView = std::span<const uint8_t>;

class ProtoWriter {
  public:
    ProtoWriter& number(uint32_t field, uint64_t value);
    ProtoWriter& bytes(uint32_t field, ByteView value);
    ProtoWriter& text(uint32_t field, std::string_view value);
    Bytes take() noexcept { return std::move(out_); }

  private:
    void varint(uint64_t value);
    void lengthDelimited(uint32_t field, const uint8_t* data, size_t size);

    Bytes out_;
};

struct ProtoField {
    enum class Kind : uint8_t {
        Number,
        Bytes,
        Fixed, // four or eight bytes, which nothing here uses
    };
    uint32_t number = 0;
    Kind kind = Kind::Fixed;
    uint64_t value = 0; // Kind::Number's
    ByteView bytes;     // Kind::Bytes', inside the message that was read

    // False: the field is of another kind, and `out` is as it was.
    bool read(uint64_t& out) const noexcept;
    bool read(ByteView& out) const noexcept;
    bool read(Bytes& out) const;
    bool read(std::string& out) const;
};

// The fields of one message, in their order. A field nobody asked about is read like
// any other, so a message that ends early is found out whatever is in it.
class ProtoReader {
  public:
    explicit ProtoReader(ByteView message) noexcept : left_(message) {}

    // Nothing at the end of the message, and nothing where it is no message.
    std::optional<ProtoField> next() noexcept;
    bool good() const noexcept { return good_; }

  private:
    std::optional<uint64_t> varint() noexcept;
    std::optional<ByteView> take(uint64_t size) noexcept;
    bool readValue(uint32_t wireType, ProtoField& field) noexcept;

    ByteView left_;
    bool good_ = true;
};

} // namespace satellite::cast
