// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_directory.h"

#include "core/bits.h"
#include "core/ipv4_util.h"
#include "net/mdns_protocol.h"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <numeric>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

namespace satellite::cast {

using mdns::AddressData;
using mdns::PointerData;
using mdns::ServiceData;
using mdns::TextData;
using mdns::WireName;

namespace {

// RFC 6762, section 5.2: a question goes out within this time, so that not everybody asks
// at once; then after a second, and each time after twice the wait, up to an hour.
constexpr TimeMs SOONEST = 20;
constexpr TimeMs LATEST = 120;
constexpr TimeMs FIRST_WAIT = SECOND;
constexpr TimeMs LONGEST_WAIT = 3600 * SECOND;
// And again near the end of a record: at 80, 85, 90 and 95 % of its time, plus up to 2 %.
constexpr int RENEWALS = 4;
constexpr TimeMs FIRST_RENEWAL_PERCENT = 80;
constexpr TimeMs RENEWAL_STEP_PERCENT = 5;
constexpr TimeMs RENEWAL_SPREAD = 50; // one part in so many

// Sections 10.1 and 10.2: how long a record outlives its goodbye, or its replacement.
constexpr TimeMs LAST_SECOND = SECOND;
// The longest time the RFC gives a record (section 10); one that asks for more gets this.
constexpr TimeMs LONGEST_HOLD = 4500 * SECOND;
constexpr TimeMs KEPT_FROM_BEFORE = 5 * SECOND;
// Room for a hundred devices of four records each, and no more, whoever is talking.
constexpr size_t MOST_RECORDS = 512;

template <typename Data> uint16_t typeOf() { return mdns::typeOf(Data{}); }

// No length in a name is a letter, so all of it can be made small.
std::string lowered(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    });
    return out;
}

// RFC 6763, section 6.4: a key is read in any case, and only the first time it stands.
std::string_view valueOf(const TextData& text, std::string_view key) {
    for (const std::string& entry : text.entries) {
        const std::string_view all = entry;
        const size_t end = std::min(all.find('='), all.size());
        if (lowered(all.substr(0, end)) != key) continue;
        return end < all.size() ? all.substr(end + 1) : std::string_view();
    }
    return {};
}

// What the bytes of one character can be (RFC 3629, section 4), without those that say
// nothing on a line: the control characters.
struct CharacterForm {
    uint8_t firstFrom;
    uint8_t firstTo;
    uint8_t secondFrom;
    uint8_t secondTo;
    size_t bytes;
};
constexpr CharacterForm CHARACTERS[] = {
    {0x20, 0x7E, 0, 0, 1},       {0xC2, 0xC2, 0xA0, 0xBF, 2}, {0xC3, 0xDF, 0x80, 0xBF, 2},
    {0xE0, 0xE0, 0xA0, 0xBF, 3}, {0xE1, 0xEC, 0x80, 0xBF, 3}, {0xED, 0xED, 0x80, 0x9F, 3},
    {0xEE, 0xEF, 0x80, 0xBF, 3}, {0xF0, 0xF0, 0x90, 0xBF, 4}, {0xF1, 0xF3, 0x80, 0xBF, 4},
    {0xF4, 0xF4, 0x80, 0x8F, 4},
};
bool isWithin(char byte, uint8_t from, uint8_t to) {
    const auto value = static_cast<uint8_t>(byte);
    return value >= from && value <= to;
}
// The bytes of the character the text begins with, or 0.
size_t characterAt(std::string_view text) {
    const auto* const form =
        std::find_if(std::begin(CHARACTERS), std::end(CHARACTERS), [&text](const auto& each) {
            return isWithin(text[0], each.firstFrom, each.firstTo);
        });
    if (form == std::end(CHARACTERS) || text.size() < form->bytes) return 0;
    if (form->bytes > 1 && !isWithin(text[1], form->secondFrom, form->secondTo)) return 0;
    for (size_t i = 2; i < form->bytes; i++) {
        if (!isWithin(text[i], 0x80, 0xBF)) return 0;
    }
    return form->bytes;
}

// A device's name is anybody's bytes, and is shown to people: whole letters on one line.
std::string onOneLine(std::string_view text) {
    std::string out;
    while (!text.empty()) {
        const size_t bytes = characterAt(text);
        out += text.substr(0, bytes);
        text.remove_prefix(std::max<size_t>(bytes, 1));
    }
    return out;
}

bool showsPictures(const TextData& text) {
    constexpr uint32_t VIDEO_OUT = 1;
    const std::string_view told = valueOf(text, "ca");
    uint32_t capabilities = 0;
    const auto [end, fault] = std::from_chars(told.data(), told.data() + told.size(), capabilities);
    return fault == std::errc() && end == told.data() + told.size() &&
           bits::anySet(capabilities, VIDEO_OUT);
}

} // namespace

CastDirectory::CastDirectory(bool loopback, uint32_t seed)
    : service_(mdns::wireName("_googlecast._tcp.local.")), loopback_(loopback), random_(seed) {}

// ---- Listening ----------------------------------------------------------------------

void CastDirectory::begin(TimeMs now) {
    for (auto& [key, records] : held_) {
        for (Held& held : records) held.endsAt = std::min(held.endsAt, now + KEPT_FROM_BEFORE);
    }
    missing_.clear();
    asking_ = true;
    settle(now);
    lookAgain(now);
}

void CastDirectory::rest() { asking_ = false; }

void CastDirectory::lookAgain(TimeMs now) {
    browse_ = {now + between(SOONEST, LATEST), FIRST_WAIT};
}

void CastDirectory::hear(std::span<const uint8_t> packet, TimeMs now) {
    auto records = mdns::readResponse(packet);
    if (!records) return;
    // Who there is, then where and what, and then the addresses: each counts only once the
    // one before it is known, and a packet may hold them in any order.
    std::stable_sort(records->begin(), records->end(),
                     [](const mdns::Record& a, const mdns::Record& b) {
                         return a.data.index() < b.data.index();
                     });
    for (mdns::Record& record : *records) keep(std::move(record), now);
    settle(now);
}

void CastDirectory::keep(mdns::Record record, TimeMs now) {
    if (!isOfUse(record)) return;
    const Key key{mdns::typeOf(record.data), lowered(record.name)};
    Held* known = nullptr;
    if (const auto said = held_.find(key); said != held_.end()) {
        for (Held& held : said->second) {
            const bool replaced = record.unique && now - held.heardAt > LAST_SECOND;
            if (replaced) held.endsAt = std::min(held.endsAt, now + LAST_SECOND);
            if (mdns::sameData(held.record.data, record.data)) known = &held;
        }
    }
    if (record.ttlS == 0) {
        if (known != nullptr) known->endsAt = std::min(known->endsAt, now + LAST_SECOND);
        return;
    }

    const TimeMs holds = std::min(record.ttlS * SECOND, LONGEST_HOLD);
    Held fresh{std::move(record), now, holds, now + holds, NEVER, 0};
    planRenewal(fresh);
    if (known != nullptr) {
        *known = std::move(fresh);
    } else if (heldCount() < MOST_RECORDS) {
        held_[key].push_back(std::move(fresh));
    }
}

void CastDirectory::settle(TimeMs now) {
    for (auto& [key, records] : held_) {
        std::erase_if(records, [&](const Held& held) { return held.endsAt <= now; });
    }
    std::erase_if(held_, [](const auto& entry) { return entry.second.empty(); });
    askForMissing(now);
}

// ---- Asking -------------------------------------------------------------------------

std::vector<mdns::Packet> CastDirectory::questions(TimeMs now) {
    settle(now);
    if (!asking_) return {};
    std::set<Key> due;
    const auto isDue = [&](Asking& asking) {
        if (asking.at > now) return false;
        asking = {now + asking.wait, std::min(asking.wait * 2, LONGEST_WAIT)};
        return true;
    };
    bool browse = isDue(browse_);
    for (auto& [key, asking] : missing_) {
        if (isDue(asking)) due.insert(key);
    }
    for (auto& [key, records] : held_) {
        for (Held& held : records) {
            if (held.renewAt > now) continue;
            held.renewals++;
            planRenewal(held);
            if (!isWanted(held.record)) continue;
            if (key.first == mdns::TYPE_PTR) {
                browse = true;
            } else {
                due.insert({key.first, held.record.name});
            }
        }
    }

    std::vector<mdns::Packet> out;
    if (browse) out = mdns::writeBrowse(service_, knownAlready(now));
    std::vector<mdns::Asked> asked;
    asked.reserve(due.size());
    for (const auto& [type, name] : due) asked.push_back({name, type});
    for (mdns::Packet& packet : mdns::writeQuestions(asked)) out.push_back(std::move(packet));
    return out;
}

TimeMs CastDirectory::wakeAt() const {
    TimeMs at = NEVER;
    for (const auto& [key, records] : held_) {
        for (const Held& held : records) at = std::min(at, held.endsAt);
    }
    if (!asking_) return at;
    at = std::min(at, browse_.at);
    for (const auto& [key, asking] : missing_) at = std::min(at, asking.at);
    for (const auto& [key, records] : held_) {
        for (const Held& held : records) at = std::min(at, held.renewAt);
    }
    return at;
}

void CastDirectory::askForMissing(TimeMs now) {
    std::map<Key, Asking> missing;
    const auto want = [&](uint16_t type, const WireName& name) {
        const Key key{type, name};
        const auto before = missing_.find(key);
        missing.emplace(key, before != missing_.end()
                                 ? before->second
                                 : Asking{now + between(SOONEST, LATEST), FIRST_WAIT});
    };
    for (const Held& pointer : pointers()) {
        const WireName& instance = std::get<PointerData>(pointer.record.data).target;
        if (!mayShowPictures(instance)) continue;
        const auto* const service = newest<ServiceData>(instance);
        if (service == nullptr) want(mdns::TYPE_SRV, instance);
        if (newest<TextData>(instance) == nullptr) want(mdns::TYPE_TXT, instance);
        if (service != nullptr && newest<AddressData>(service->host) == nullptr) {
            want(mdns::TYPE_A, service->host);
        }
    }
    missing_ = std::move(missing);
}

void CastDirectory::planRenewal(Held& held) {
    if (held.renewals == RENEWALS) {
        held.renewAt = NEVER;
        return;
    }
    const TimeMs percent = FIRST_RENEWAL_PERCENT + (RENEWAL_STEP_PERCENT * held.renewals);
    held.renewAt =
        held.heardAt + (held.holds * percent / 100) + between(0, held.holds / RENEWAL_SPREAD);
}

TimeMs CastDirectory::between(TimeMs least, TimeMs most) {
    return std::uniform_int_distribution<TimeMs>(least, most)(random_);
}

// Section 7.1: a device may leave its answer out only while half of its time or more is left.
std::vector<mdns::Known> CastDirectory::knownAlready(TimeMs now) const {
    std::vector<mdns::Known> out;
    for (const Held& pointer : pointers()) {
        const TimeMs left = pointer.endsAt - now;
        if (left * 2 < pointer.holds) continue;
        out.push_back({std::get<PointerData>(pointer.record.data).target,
                       static_cast<uint32_t>(left / SECOND)});
    }
    return out;
}

// ---- What is known ------------------------------------------------------------------

std::vector<AnnouncedDevice> CastDirectory::devices() const {
    std::vector<AnnouncedDevice> out;
    for (const Held& pointer : pointers()) {
        auto device = deviceOf(std::get<PointerData>(pointer.record.data).target);
        if (!device) continue;
        const bool taken = std::any_of(out.begin(), out.end(), [&](const AnnouncedDevice& other) {
            return other.id == device->id;
        });
        if (!taken) out.push_back(std::move(*device));
    }
    std::sort(out.begin(), out.end(), [](const AnnouncedDevice& a, const AnnouncedDevice& b) {
        return std::tie(a.name, a.id) < std::tie(b.name, b.id);
    });
    return out;
}

std::optional<AnnouncedDevice> CastDirectory::deviceOf(const WireName& instance) const {
    const auto* const service = newest<ServiceData>(instance);
    const auto* const text = newest<TextData>(instance);
    if (service == nullptr || service->port == 0 || text == nullptr || !showsPictures(*text)) {
        return std::nullopt;
    }
    AnnouncedDevice device;
    device.id = valueOf(*text, "id");
    device.name = onOneLine(valueOf(*text, "fn"));
    device.model = onOneLine(valueOf(*text, "md"));
    device.addresses = addressesOf(service->host);
    device.port = service->port;
    if (device.id.empty() || device.name.empty() || device.addresses.empty()) return std::nullopt;
    return device;
}

std::vector<uint32_t> CastDirectory::addressesOf(const WireName& host) const {
    const auto found = held_.find({typeOf<AddressData>(), lowered(host)});
    if (found == held_.end()) return {};
    std::vector<std::pair<TimeMs, uint32_t>> byAge;
    byAge.reserve(found->second.size());
    for (const Held& held : found->second) {
        byAge.emplace_back(held.heardAt, std::get<AddressData>(held.record.data).ipv4);
    }
    std::stable_sort(byAge.begin(), byAge.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<uint32_t> out;
    out.reserve(byAge.size());
    for (const auto& [heardAt, ipv4] : byAge) out.push_back(ipv4);
    return out;
}

const std::vector<CastDirectory::Held>& CastDirectory::pointers() const {
    static const std::vector<Held> none;
    const auto found = held_.find({typeOf<PointerData>(), service_});
    return found != held_.end() ? found->second : none;
}

template <typename Data> const Data* CastDirectory::newest(const WireName& name) const {
    const auto found = held_.find({typeOf<Data>(), lowered(name)});
    if (found == held_.end()) return nullptr;
    const auto latest =
        std::max_element(found->second.begin(), found->second.end(),
                         [](const Held& a, const Held& b) { return a.heardAt < b.heardAt; });
    return &std::get<Data>(latest->record.data);
}

bool CastDirectory::isOfUse(const mdns::Record& record) const {
    if (const auto* const pointer = std::get_if<PointerData>(&record.data)) {
        return mdns::nameEqCi(record.name, service_) &&
               mdns::isInstanceOf(pointer->target, service_);
    }
    if (const auto* const address = std::get_if<AddressData>(&record.data)) {
        return leadsToDevice(address->ipv4) && isWanted(record);
    }
    return isWanted(record);
}

// Whether it says something of a device that may show pictures.
bool CastDirectory::isWanted(const mdns::Record& record) const {
    return std::any_of(pointers().begin(), pointers().end(), [&](const Held& pointer) {
        const WireName& instance = std::get<PointerData>(pointer.record.data).target;
        switch (mdns::typeOf(record.data)) {
        case mdns::TYPE_PTR:
            return true;
        case mdns::TYPE_A: {
            const auto* const service = newest<ServiceData>(instance);
            return service != nullptr && mdns::nameEqCi(service->host, record.name) &&
                   mayShowPictures(instance);
        }
        default:
            return mdns::nameEqCi(instance, record.name);
        }
    });
}

bool CastDirectory::mayShowPictures(const WireName& instance) const {
    const auto* const text = newest<TextData>(instance);
    return text == nullptr || showsPictures(*text);
}

bool CastDirectory::leadsToDevice(uint32_t ipv4) const {
    constexpr uint8_t FIRST_OF_GROUPS = 224; // and what lies above is not in use
    if (isLoopbackNbo(ipv4)) return loopback_;
    const uint8_t first = bits::byteOf(ipv4, 0U);
    return first != 0 && first < FIRST_OF_GROUPS;
}

size_t CastDirectory::heldCount() const {
    return std::accumulate(held_.begin(), held_.end(), size_t{0},
                           [](size_t sum, const auto& entry) { return sum + entry.second.size(); });
}

} // namespace satellite::cast
