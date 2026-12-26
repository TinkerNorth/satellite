// SPDX-License-Identifier: LGPL-3.0-or-later
// Fuzz target for the STUN Binding Request parser and ICE-lite check handler.
#include "core/cast/ice_lite.h"
#include "core/cast/stun_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace satellite::cast;

namespace {

void require(bool ok) {
    if (!ok) std::abort();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::span<const uint8_t> datagram(data, size);
    const auto parsed = parseStunBindingRequest(datagram, "evtj:h6vY", "VOkJxbRl1RmTxUk/WvJxBt");
    IceLite ice("evtj", "VOkJxbRl1RmTxUk/WvJxBt", "h6vY");
    std::array<uint8_t, STUN_RESPONSE_MAX_BYTES> resp{};
    const satellite::screen::MediaAddress from{0x0100007FU, 50000};
    const IceLite::Outcome out = ice.onBindingRequest(datagram, from, 1'000'000, resp);
    require(out.valid == parsed.has_value());
    if (out.valid) {
        require(out.responseBytes > STUN_HEADER_BYTES && out.responseBytes <= resp.size());
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_stun_wire", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_stun_wire", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
