// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/proto_wire.h"

#include "core/bits.h"

namespace satellite::cast {

namespace {

// A tag is the field's number and, in its low three bits, how its value is written.
constexpr uint32_t WIRE_NUMBER = 0;
constexpr uint32_t WIRE_EIGHT_BYTES = 1;
constexpr uint32_t WIRE_BYTES = 2;
constexpr uint32_t WIRE_FOUR_BYTES = 5;
constexpr uint32_t WIRE_TYPE_BITS = 3;
constexpr uint32_t WIRE_TYPE_MASK = 7;

constexpr uint32_t BITS_PER_GROUP = 7;
constexpr uint32_t MORE_GROUPS = 0x80;
constexpr uint32_t LAST_GROUP_AT = 63; // of the ten groups 64 bits take, with one bit left
constexpr uint64_t MAX_TAG = 0xFFFFFFFF;

const uint8_t* asBytes(std::string_view text) noexcept {
    return reinterpret_cast<const uint8_t*>(text.data());
}

} // namespace

void ProtoWriter::varint(uint64_t value) {
    while (value >= MORE_GROUPS) {
        out_.push_back(bits::lowByte(value | MORE_GROUPS));
        value >>= BITS_PER_GROUP;
    }
    out_.push_back(bits::lowByte(value));
}

void ProtoWriter::lengthDelimited(uint32_t field, const uint8_t* data, size_t size) {
    varint((field << WIRE_TYPE_BITS) | WIRE_BYTES);
    varint(size);
    out_.insert(out_.end(), data, data + size);
}

ProtoWriter& ProtoWriter::number(uint32_t field, uint64_t value) {
    varint((field << WIRE_TYPE_BITS) | WIRE_NUMBER);
    varint(value);
    return *this;
}

ProtoWriter& ProtoWriter::bytes(uint32_t field, ByteView value) {
    lengthDelimited(field, value.data(), value.size());
    return *this;
}

ProtoWriter& ProtoWriter::text(uint32_t field, std::string_view value) {
    lengthDelimited(field, asBytes(value), value.size());
    return *this;
}

bool ProtoField::read(uint64_t& out) const noexcept {
    if (kind != Kind::Number) return false;
    out = value;
    return true;
}

bool ProtoField::read(ByteView& out) const noexcept {
    if (kind != Kind::Bytes) return false;
    out = bytes;
    return true;
}

bool ProtoField::read(Bytes& out) const {
    if (kind != Kind::Bytes) return false;
    out.assign(bytes.begin(), bytes.end());
    return true;
}

bool ProtoField::read(std::string& out) const {
    if (kind != Kind::Bytes) return false;
    out.assign(bytes.begin(), bytes.end());
    return true;
}

std::optional<uint64_t> ProtoReader::varint() noexcept {
    uint64_t value = 0;
    for (uint32_t shift = 0; shift <= LAST_GROUP_AT; shift += BITS_PER_GROUP) {
        if (left_.empty()) return std::nullopt;
        const uint8_t byte = left_.front();
        left_ = left_.subspan(1);
        if (shift == LAST_GROUP_AT && byte > 1) return std::nullopt;
        value |= bits::u64(byte & (MORE_GROUPS - 1)) << shift;
        if (!bits::anySet(byte, MORE_GROUPS)) return value;
    }
    return std::nullopt;
}

std::optional<ByteView> ProtoReader::take(uint64_t size) noexcept {
    if (size > left_.size()) return std::nullopt;
    const ByteView taken = left_.first(static_cast<size_t>(size));
    left_ = left_.subspan(taken.size());
    return taken;
}

bool ProtoReader::readValue(uint32_t wireType, ProtoField& field) noexcept {
    if (wireType == WIRE_NUMBER) {
        const auto value = varint();
        field.kind = ProtoField::Kind::Number;
        field.value = value.value_or(0);
        return value.has_value();
    }
    if (wireType == WIRE_BYTES) {
        const auto size = varint();
        const auto bytes = size ? take(*size) : std::nullopt;
        field.kind = ProtoField::Kind::Bytes;
        field.bytes = bytes.value_or(ByteView{});
        return bytes.has_value();
    }
    field.kind = ProtoField::Kind::Fixed;
    if (wireType == WIRE_EIGHT_BYTES) return take(sizeof(uint64_t)).has_value();
    if (wireType == WIRE_FOUR_BYTES) return take(sizeof(uint32_t)).has_value();
    return false;
}

std::optional<ProtoField> ProtoReader::next() noexcept {
    if (!good_ || left_.empty()) return std::nullopt;
    const auto tag = varint();
    ProtoField field;
    good_ = tag.has_value() && *tag <= MAX_TAG;
    if (!good_) return std::nullopt;
    field.number = static_cast<uint32_t>(*tag >> WIRE_TYPE_BITS);
    good_ = field.number != 0 &&
            readValue(static_cast<uint32_t>(*tag & uint64_t{WIRE_TYPE_MASK}), field);
    if (!good_) return std::nullopt;
    return field;
}

} // namespace satellite::cast
