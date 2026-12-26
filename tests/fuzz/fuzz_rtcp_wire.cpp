// SPDX-License-Identifier: LGPL-3.0-or-later
// Fuzz target for the zero-allocation compound RTCP decoder (RR/SR/NACK/PLI/FIR/TWCC/BYE).
#include "core/cast/rtcp_wire.h"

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
    const std::span<const uint8_t> packet(data, size);
    RtcpInbound out;
    const bool ok = decodeCompoundRtcp(packet, out);
    if (ok) {
        require(out.reportCount <= RtcpInbound::MAX_REPORT_BLOCKS);
        require(out.nackCount <= RtcpInbound::MAX_NACKS);
        require(out.twcc.count <= TwccFeedback::MAX_PACKETS);
        if (!out.twcc.present) require(out.twcc.count == 0);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_rtcp_wire", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_rtcp_wire", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
