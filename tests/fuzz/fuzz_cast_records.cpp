// SPDX-License-Identifier: LGPL-3.0-or-later

// What anybody on the network says of Cast devices: each packet stands behind two bytes of
// its length and comes a moment after the one before. Whatever they say, the list stays
// small and fit to be shown, and what is asked for lies ahead.
#include "core/byte_order.h"
#include "net/cast_directory.h"
#include "net/mdns_protocol.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace satellite::cast;

namespace {

constexpr size_t MOST_DEVICES = 512;

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

void lookAt(const AnnouncedDevice& device) {
    require(!device.id.empty() && !device.name.empty());
    require(!device.addresses.empty() && device.port != 0);
    require(std::none_of(device.name.begin(), device.name.end(),
                         [](char c) { return static_cast<uint8_t>(c) < 0x20; }));
}

// Also what this PC would ask is a query to the one who answers for it.
void readBack(const mdns::Packet& packet) {
    mdns::Header header;
    std::vector<mdns::Question> questions;
    std::vector<mdns::Answer> known;
    require(mdns::parsePacket(packet.data(), packet.size(), header, questions, known));
    require(!questions.empty() || !known.empty());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    CastDirectory directory(true, 1);
    TimeMs now = 0;
    directory.begin(now);
    std::span<const uint8_t> left(data, size);
    while (left.size() >= 2) {
        const size_t length = std::min<size_t>(satellite::readBE16(left.data()), left.size() - 2);
        directory.hear(left.subspan(2, length), now);
        left = left.subspan(2 + length);

        const auto devices = directory.devices();
        require(devices.size() <= MOST_DEVICES);
        for (const AnnouncedDevice& device : devices) lookAt(device);
        now = std::max(now + 1, std::min(directory.wakeAt(), now + 60'000));
        for (const mdns::Packet& packet : directory.questions(now)) readBack(packet);
        require(directory.wakeAt() > now);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_cast_records", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_cast_records", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
