// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/mdns_records.h"

#include "core/bits.h"
#include "core/byte_order.h"
#include "net/mdns_protocol.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace mdns {

namespace bits = satellite::bits;
using satellite::readBE16;
using satellite::readBE32;

namespace {

using View = std::span<const uint8_t>;

constexpr size_t HEADER_BYTES = 12;
constexpr size_t RECORD_FIXED_BYTES = 10; // type, class, TTL and the data's length
constexpr size_t QUESTION_FIXED_BYTES = 4;
constexpr size_t SERVICE_FIXED_BYTES = 6; // priority, weight and port
constexpr uint32_t RESPONSE_BIT = 0x8000;
constexpr uint32_t OPCODE_AND_ERROR = 0x780F; // both 0 in every mDNS message
constexpr uint16_t MORE_FOLLOWS = 0x0200;     // the "truncated" bit of a query
// What a packet holds without being cut up on any link it is likely to cross.
constexpr size_t MOST_PACKET_BYTES = 1400;

struct SameData {
    bool operator()(const PointerData& a, const PointerData& b) const {
        return nameEqCi(a.target, b.target);
    }
    bool operator()(const ServiceData& a, const ServiceData& b) const {
        return a.port == b.port && nameEqCi(a.host, b.host);
    }
    bool operator()(const TextData& a, const TextData& b) const { return a.entries == b.entries; }
    bool operator()(const AddressData& a, const AddressData& b) const { return a.ipv4 == b.ipv4; }
    template <typename A, typename B> bool operator()(const A&, const B&) const { return false; }
};

// ---- Reading ------------------------------------------------------------------------

// The name that fills `size` bytes at `at`, and no fewer.
bool readNameThatFills(View packet, size_t at, size_t size, WireName& out) {
    return readWireName(packet.data(), packet.size(), at, out) == size;
}

std::optional<RecordData> readText(View data) {
    TextData out;
    while (!data.empty()) {
        const size_t size = data[0];
        if (size + 1 > data.size()) return std::nullopt;
        const View entry = data.subspan(1, size);
        out.entries.emplace_back(entry.begin(), entry.end());
        data = data.subspan(1 + size);
    }
    return out;
}

// Nothing for a type nobody here asks for, or for data that does not fit its type.
std::optional<RecordData> readData(View packet, uint16_t type, size_t at, size_t size) {
    const View data = packet.subspan(at, size);
    switch (type) {
    case TYPE_PTR: {
        PointerData out;
        if (!readNameThatFills(packet, at, size, out.target)) return std::nullopt;
        return out;
    }
    case TYPE_SRV: {
        ServiceData out;
        if (size <= SERVICE_FIXED_BYTES ||
            !readNameThatFills(packet, at + SERVICE_FIXED_BYTES, size - SERVICE_FIXED_BYTES,
                               out.host)) {
            return std::nullopt;
        }
        out.port = readBE16(data.data() + 4);
        return out;
    }
    case TYPE_TXT:
        return readText(data);
    case TYPE_A: {
        AddressData out;
        if (size != sizeof(out.ipv4)) return std::nullopt;
        std::memcpy(&out.ipv4, data.data(), size);
        return out;
    }
    default:
        return std::nullopt;
    }
}

// Steps over the record at `at`, and adds it to `out` when it is of use. False when the
// packet ends inside it.
bool readRecord(View packet, size_t& at, std::vector<Record>& out) {
    Record record;
    const size_t name = readWireName(packet.data(), packet.size(), at, record.name);
    if (name == 0 || packet.size() - at - name < RECORD_FIXED_BYTES) return false;
    const uint8_t* const fixed = packet.data() + at + name;
    const uint16_t type = readBE16(fixed);
    const uint32_t recordClass = readBE16(fixed + 2);
    const size_t dataSize = readBE16(fixed + 8);
    const size_t dataAt = at + name + RECORD_FIXED_BYTES;
    if (packet.size() - dataAt < dataSize) return false;
    at = dataAt + dataSize;

    record.unique = bits::anySet(recordClass, CACHE_FLUSH_BIT) && type != TYPE_PTR;
    record.ttlS = readBE32(fixed + 4);
    auto data = readData(packet, type, dataAt, dataSize);
    if (data && (recordClass & ~bits::u32(CACHE_FLUSH_BIT)) == CLASS_IN) {
        record.data = std::move(*data);
        out.push_back(std::move(record));
    }
    return true;
}

bool skipQuestion(View packet, size_t& at) {
    WireName name;
    const size_t size = readWireName(packet.data(), packet.size(), at, name);
    if (size == 0 || packet.size() - at - size < QUESTION_FIXED_BYTES) return false;
    at += size + QUESTION_FIXED_BYTES;
    return true;
}

// ---- Writing ------------------------------------------------------------------------

void addU16(Packet& out, uint16_t value) {
    out.push_back(bits::byteOf(uint32_t{value}, 1U));
    out.push_back(bits::byteOf(uint32_t{value}, 0U));
}

void addName(Packet& out, const WireName& name) { out.insert(out.end(), name.begin(), name.end()); }

// Queries, one behind another as each fills up.
class QueryWriter {
  public:
    void ask(const Asked& question) {
        makeRoom(question.name.size() + QUESTION_FIXED_BYTES, false);
        addName(packet(), question.name);
        addU16(packet(), question.type);
        addU16(packet(), CLASS_IN);
        questions_++;
        count(QUESTIONS_AT, questions_);
    }

    void know(const WireName& service, const Known& known) {
        makeRoom(service.size() + RECORD_FIXED_BYTES + known.target.size(), true);
        addName(packet(), service);
        addU16(packet(), TYPE_PTR);
        addU16(packet(), CLASS_IN);
        addU16(packet(), bits::low16(known.ttlS >> 16U));
        addU16(packet(), bits::low16(known.ttlS));
        addU16(packet(), static_cast<uint16_t>(known.target.size()));
        addName(packet(), known.target);
        answers_++;
        count(ANSWERS_AT, answers_);
    }

    std::vector<Packet> take() { return std::move(packets_); }

  private:
    static constexpr size_t FLAGS_AT = 2;
    static constexpr size_t QUESTIONS_AT = 4;
    static constexpr size_t ANSWERS_AT = 6;

    Packet& packet() { return packets_.back(); }
    void count(size_t at, uint16_t value) { satellite::writeBE16(packet().data() + at, value); }

    // `continues`: what comes belongs to the question before it.
    void makeRoom(size_t bytes, bool continues) {
        if (!packets_.empty() && packet().size() + bytes <= MOST_PACKET_BYTES) return;
        if (!packets_.empty() && continues) count(FLAGS_AT, MORE_FOLLOWS);
        packets_.emplace_back(HEADER_BYTES);
        questions_ = 0;
        answers_ = 0;
    }

    std::vector<Packet> packets_;
    uint16_t questions_ = 0;
    uint16_t answers_ = 0;
};

} // namespace

WireName wireName(std::string_view dotted) {
    WireName out;
    while (!dotted.empty()) {
        const std::string_view label = dotted.substr(0, dotted.find('.'));
        out.push_back(static_cast<char>(label.size()));
        out.append(label);
        dotted.remove_prefix(std::min(label.size() + 1, dotted.size()));
    }
    out.push_back('\0');
    return out;
}

bool isInstanceOf(const WireName& name, const WireName& service) {
    const size_t label = name.empty() ? 0 : static_cast<uint8_t>(name[0]);
    return label != 0 && name.size() > label + 1 && nameEqCi(name.substr(label + 1), service);
}

uint16_t typeOf(const RecordData& data) noexcept {
    constexpr uint16_t TYPES[] = {TYPE_PTR, TYPE_SRV, TYPE_TXT, TYPE_A};
    static_assert(std::size(TYPES) == std::variant_size_v<RecordData>);
    return TYPES[data.index()];
}

bool sameData(const RecordData& a, const RecordData& b) { return std::visit(SameData{}, a, b); }

std::optional<std::vector<Record>> readResponse(std::span<const uint8_t> packet) {
    if (packet.size() < HEADER_BYTES) return std::nullopt;
    const uint32_t flags = readBE16(packet.data() + 2);
    if (!bits::anySet(flags, RESPONSE_BIT) || bits::anySet(flags, OPCODE_AND_ERROR)) {
        return std::nullopt;
    }
    size_t at = HEADER_BYTES;
    for (uint32_t left = readBE16(packet.data() + 4); left > 0; left--) {
        if (!skipQuestion(packet, at)) return std::nullopt;
    }
    // Answers, authorities and additional records are of one form. A response has no
    // authorities, so none are told apart here.
    const uint32_t records = uint32_t{readBE16(packet.data() + 6)} + readBE16(packet.data() + 8) +
                             readBE16(packet.data() + 10);
    std::vector<Record> out;
    for (uint32_t i = 0; i < records; i++) {
        if (!readRecord(packet, at, out)) return std::nullopt;
    }
    return out;
}

std::vector<Packet> writeQuestions(std::span<const Asked> questions) {
    QueryWriter out;
    for (const Asked& question : questions) out.ask(question);
    return out.take();
}

std::vector<Packet> writeBrowse(const WireName& service, std::span<const Known> known) {
    QueryWriter out;
    out.ask({service, TYPE_PTR});
    for (const Known& one : known) out.know(service, one);
    return out.take();
}

} // namespace mdns
