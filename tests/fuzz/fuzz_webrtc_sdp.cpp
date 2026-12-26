// SPDX-License-Identifier: LGPL-3.0-or-later
// Fuzz target for the strict WebRTC SDP offer parser and answer builder.
#include "core/cast/webrtc_sdp.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

using namespace satellite::cast;

namespace {

void require(bool ok) {
    if (!ok) std::abort();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const auto offer = parseOfferSdp(text);
    if (!offer) return 0;

    SdpAnswerConfig cfg;
    cfg.localUfrag = "satUfrag";
    cfg.localPwd = "satellitePassword0123456";
    cfg.cname = "satellite-cast";
    cfg.videoSsrc = 0x11223344U;
    cfg.audioSsrc = 0x55667788U;
    cfg.wantAudio = true;
    cfg.port = 9880;
    cfg.candidateIpv4s = {0x0100007FU};
    const auto built = buildAnswerSdp(*offer, cfg);
    if (built) {
        const auto reparsed = parseOfferSdp(built->sdp);
        require(reparsed.has_value());
        require(reparsed->sections.size() == offer->sections.size());
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_webrtc_sdp", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_webrtc_sdp", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
