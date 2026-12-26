// SPDX-License-Identifier: LGPL-3.0-or-later

// What a device answers the challenge with, judged by Google's authorities: whatever the
// bytes, it is refused, for nobody here can sign. The seeds carry the certificates of
// devices that were sold, so the way to the last check is open.
#include "core/cast/device_auth.h"
#include "net/cast_certificates.h"
#include "net/cast_device_auth.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

using namespace satellite::cast;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

// Any certificate will do for the one of the connection: it is as good as its dates.
struct Judge {
    CastAnchors anchors = castAnchors();
    const Certificate& link = anchors.devices.at(0);
    int64_t nowS = link.dates.untilS - 86'400;
};

void readEveryPart(const Certificate& one) {
    const auto again = readCertificate(one.der);
    require(again && again->dates == one.dates);
    require(keyHashOf(*again) == keyHashOf(one) && serialOf(*again) == serialOf(one));
    require(isForSoundOnly(*again) == isForSoundOnly(one));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const Judge judge;
    const ByteView bytes(data, size);
    AuthNonce nonce;
    nonce.fill(7);
    require(judgeDevice({bytes, judge.link.der, nonce, judge.nowS}, judge.anchors) !=
            AuthFault::None);

    const auto list = readRevocationList(bytes);
    if (list && isInForce(*list, judge.anchors.revocations, list->dates.fromS)) {
        require(list->signedPart == judge.anchors.known->signedPart);
    }
    const auto certificate = readCertificate(bytes);
    if (certificate) readEveryPart(*certificate);
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_cast_auth", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_cast_auth", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
