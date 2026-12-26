// SPDX-License-Identifier: LGPL-3.0-or-later

// What a search on the network reads and sends: the records of a response with what they
// say, and questions with what this PC knows already (RFC 6762). mdns_protocol.h is the
// other side, which answers for this PC. Pure, like it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mdns {

// A name as its labels stand in a packet without compression, each behind its length and
// the empty one last. A label may hold a dot, so the dotted spelling cannot carry it. Two
// are compared with nameEqCi, for no length is a letter.
using WireName = std::string;

// From "_service._tcp.local." and the like, where no label holds a dot.
WireName wireName(std::string_view dotted);
// Whether `name` is one label under `service`.
bool isInstanceOf(const WireName& name, const WireName& service);

struct PointerData {
    WireName target;
};
struct ServiceData {
    WireName host;
    uint16_t port = 0;
};
struct TextData {
    std::vector<std::string> entries;
};
struct AddressData {
    uint32_t ipv4 = 0; // network order
};
using RecordData = std::variant<PointerData, ServiceData, TextData, AddressData>;

uint16_t typeOf(const RecordData& data) noexcept;
bool sameData(const RecordData& a, const RecordData& b);

struct Record {
    WireName name;
    uint32_t ttlS = 0; // 0: it is no longer so
    // All there is of this name and type is in this packet. Never of a pointer, which is one
    // of many whatever it says (section 10.2).
    bool unique = false;
    RecordData data;
};

// The answers and additional records of a response that are of one of these types, in
// their order. Nothing for a query, for an error, or for bytes that do not hold together.
std::optional<std::vector<Record>> readResponse(std::span<const uint8_t> packet);

struct Asked {
    WireName name;
    uint16_t type = 0;
};
struct Known {
    WireName target;
    uint32_t ttlS = 0; // what is left of it
};

using Packet = std::vector<uint8_t>;

// One question each, in as few packets as they fit.
std::vector<Packet> writeQuestions(std::span<const Asked> questions);
// Who offers `service`, except for those known (RFC 6762, 7.1). What one packet cannot
// hold follows in further ones, and all but the last say so.
std::vector<Packet> writeBrowse(const WireName& service, std::span<const Known> known);

} // namespace mdns
