// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast devices around this PC, as they announce themselves (`_googlecast._tcp.local`,
// RFC 6762 and 6763): what was heard and for how long it holds, and what to ask next. No
// socket and no clock: net/cast_querier.h carries the packets.
#pragma once

#include "core/cast/cast_clock.h"
#include "net/mdns_records.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace satellite::cast {

struct AnnouncedDevice {
    std::string id; // the device's own identifier, which never leaves this PC
    std::string name;
    std::string model;
    std::vector<uint32_t> addresses; // network order, the one heard last first; never empty
    uint16_t port = 0;

    bool operator==(const AnnouncedDevice&) const = default;
};

class CastDirectory {
  public:
    // `loopback`: a device on this PC itself counts, which only a stand-in can be.
    CastDirectory(bool loopback, uint32_t seed);

    // Listening begins. What was known before stays only if it is heard again soon: it may
    // have left while nobody listened.
    void begin(TimeMs now);
    // Listening is over: nothing is asked any more, and what was heard holds for as long as
    // it was said to.
    void rest();
    // Someone looks again: the questions, which come ever more seldom, start over.
    void lookAgain(TimeMs now);
    void hear(std::span<const uint8_t> packet, TimeMs now);
    // The questions that are due by now.
    std::vector<mdns::Packet> questions(TimeMs now);
    // When the next question is due, or the next record ends.
    TimeMs wakeAt() const;

    // Those that can show a picture, by name, as of the last call with a time.
    std::vector<AnnouncedDevice> devices() const;

  private:
    struct Held {
        mdns::Record record;
        TimeMs heardAt = 0;
        TimeMs holds = 0; // for this long, as the device said
        TimeMs endsAt = 0;
        TimeMs renewAt = 0;
        int renewals = 0; // times it was asked for again, as its end came near
    };
    struct Asking {
        TimeMs at = 0;
        TimeMs wait = 0; // until the next one
    };
    // A type and a name: what a question asks for and a record answers.
    using Key = std::pair<uint16_t, mdns::WireName>;

    void settle(TimeMs now);
    void keep(mdns::Record record, TimeMs now);
    void askForMissing(TimeMs now);
    void planRenewal(Held& held);
    TimeMs between(TimeMs least, TimeMs most);

    bool isOfUse(const mdns::Record& record) const;
    bool isWanted(const mdns::Record& record) const;
    bool mayShowPictures(const mdns::WireName& instance) const;
    bool leadsToDevice(uint32_t ipv4) const;
    size_t heldCount() const;
    const std::vector<Held>& pointers() const;
    template <typename Data> const Data* newest(const mdns::WireName& name) const;
    std::vector<uint32_t> addressesOf(const mdns::WireName& host) const;
    std::vector<mdns::Known> knownAlready(TimeMs now) const;
    std::optional<AnnouncedDevice> deviceOf(const mdns::WireName& instance) const;

    mdns::WireName service_;
    bool loopback_;
    std::minstd_rand random_;
    bool asking_ = false;
    // By name in small letters, first heard first. A name of which nothing is held is not in it.
    std::map<Key, std::vector<Held>> held_;
    std::map<Key, Asking> missing_;
    Asking browse_;
};

} // namespace satellite::cast
