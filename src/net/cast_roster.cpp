// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_roster.h"

#include "core/hex.h"

#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace satellite::cast {

namespace {

constexpr size_t TARGET_BYTES = 8;      // two devices share one once in some 10^19 pairs
constexpr size_t MOST_REMEMBERED = 256; // anybody on the network can make devices up

} // namespace

std::string castTarget(std::string_view machineId, std::string_view deviceId) {
    std::string text(machineId);
    text += '\0';
    text += deviceId;
    std::array<uint8_t, SHA256_DIGEST_LENGTH> hash{};
    if (SHA256(reinterpret_cast<const uint8_t*>(text.data()), text.size(), hash.data()) ==
        nullptr) {
        return {};
    }
    return "cast:" + hexEncode(hash.data(), TARGET_BYTES);
}

std::vector<screen::CastDevice> CastRoster::meet(const std::vector<AnnouncedDevice>& around,
                                                 const std::set<screen::CastRef>& inUse) {
    std::vector<screen::CastDevice> out;
    std::set<screen::CastRef> stay = inUse;
    for (const AnnouncedDevice& device : around) {
        const std::string target = castTarget(machineId_, device.id);
        if (target.empty()) continue;
        const auto [entry, isNew] = refs_.try_emplace(device.id, last_ + 1);
        if (isNew) last_++;
        const screen::CastRef ref = entry->second;
        known_[ref] = device;
        stay.insert(ref);
        screen::CastDevice dev;
        dev.ref = ref;
        dev.target = target;
        dev.name = device.name;
        dev.model = device.model;
        dev.addresses = device.addresses;
        out.push_back(std::move(dev));
    }
    for (auto known = known_.begin(); known != known_.end() && known_.size() > MOST_REMEMBERED;) {
        if (stay.contains(known->first)) {
            ++known;
            continue;
        }
        refs_.erase(known->second.id);
        known = known_.erase(known);
    }
    return out;
}

const AnnouncedDevice* CastRoster::find(screen::CastRef device) const {
    const auto known = known_.find(device);
    return known != known_.end() ? &known->second : nullptr;
}

} // namespace satellite::cast
