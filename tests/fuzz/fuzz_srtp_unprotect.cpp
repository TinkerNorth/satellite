// SPDX-License-Identifier: LGPL-3.0-or-later
// Fuzz target for SRTP/SRTCP unprotect (AEAD_AES_128_GCM, AEAD_AES_256_GCM, and
// AES_128_CM_HMAC_SHA1_80) and RTCP decode of unprotected bytes.
#include "core/cast/rtcp_wire.h"
#include "net/srtp_session.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>

using namespace satellite::net;
using namespace satellite::cast;

namespace {

void require(bool ok) {
    if (!ok) std::abort();
}

struct FuzzSessions {
    std::unique_ptr<SrtpSession> gcm128;
    std::unique_ptr<SrtpSession> gcm256;
    std::unique_ptr<SrtpSession> aesCm;

    FuzzSessions() {
        const std::array<uint8_t, 32> key = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                             0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
                                             0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                             0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
        const std::array<uint8_t, 14> salt = {0x51, 0x75, 0x69, 0x64, 0x20, 0x70, 0x72,
                                              0x6f, 0x20, 0x71, 0x75, 0x6f, 0xaa, 0xbb};
        gcm128 = SrtpSession::create(SrtpProfile::Aes128Gcm, std::span(key).first(16),
                                     std::span(salt).first(12), SrtpSession::Direction::Unprotect);
        gcm256 = SrtpSession::create(SrtpProfile::Aes256Gcm, key, std::span(salt).first(12),
                                     SrtpSession::Direction::Unprotect);
        aesCm = SrtpSession::create(SrtpProfile::Aes128CmSha1_80, std::span(key).first(16), salt,
                                    SrtpSession::Direction::Unprotect);
        require(gcm128 != nullptr && gcm256 != nullptr && aesCm != nullptr);
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > 2048) return 0;
    const FuzzSessions sessions;
    std::array<uint8_t, 2048> buf{};

    const auto run = [&](SrtpSession& s) {
        std::copy_n(data, size, buf.begin());
        const size_t rtcpLen = s.unprotectRtcp(buf, size);
        require(rtcpLen < size);
        if (rtcpLen > 0) {
            RtcpInbound parsed;
            const bool ok = decodeCompoundRtcp(std::span(buf).first(rtcpLen), parsed);
            if (ok) require(parsed.reportCount <= RtcpInbound::MAX_REPORT_BLOCKS);
        }
        std::copy_n(data, size, buf.begin());
        const size_t rtpLen = s.unprotectRtp(buf, size);
        require(rtpLen < size);
    };
    run(*sessions.gcm128);
    run(*sessions.gcm256);
    run(*sessions.aesCm);
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_srtp_unprotect", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_srtp_unprotect", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
