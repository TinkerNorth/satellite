// SPDX-License-Identifier: LGPL-3.0-or-later

// The media lane's open path: bytes from anyone on the network, through the clear
// header, the replay window and the tag, under both ciphers. Each input is taken
// once as a datagram off the wire and once as a message a paired client sealed,
// which then reaches every decoder.
#include "core/screen/media_wire.h"
#include "net/media_crypto.h"

#include <sodium.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

using namespace satellite::screen;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

constexpr uint32_t STREAM_ID = 0xADC0FFEB; // the vectors', so a seed passes the header

MediaKeyBytes harnessKey() {
    MediaKeyBytes key{};
    key.fill(0x5C);
    return key;
}

// Each kind has its own decoder, so no input may satisfy two of them.
void decodeEvery(std::span<const uint8_t> inner) {
    const int accepted = (decodeVideo(inner) ? 1 : 0) + (decodeAudio(inner) ? 1 : 0) +
                         (decodeProbe(inner) ? 1 : 0) + (decodePong(inner) ? 1 : 0) +
                         (decodeIdle(inner) ? 1 : 0) + (decodeEnd(inner) ? 1 : 0) +
                         (decodePing(inner) ? 1 : 0) + (decodeReport(inner) ? 1 : 0) +
                         (decodeProbeAck(inner) ? 1 : 0);
    require(accepted <= 1);
    require(accepted == 0 || mediaKindOf(inner) != MediaKind::Unknown);
}

void openHostile(MediaCipher cipher, std::span<const uint8_t> input) {
    MediaOpener opener(cipher, harnessKey(), STREAM_ID);
    std::vector<uint8_t> datagram(input.begin(), input.end());
    // The seeds are sealed under another key, so nothing here may open.
    require(!opener.open(datagram));
    require(!opener.window().any());
}

void openAuthenticated(MediaCipher cipher, std::span<const uint8_t> input) {
    const std::span<const uint8_t> message =
        input.first(std::min(input.size(), MEDIA_INNER_MAX_BYTES));
    std::vector<uint8_t> datagram(MEDIA_OVERHEAD_BYTES + message.size());
    std::copy(message.begin(), message.end(), datagram.begin() + MEDIA_CLEAR_HEADER_BYTES);
    MediaSealer sealer(cipher, harnessKey(), STREAM_ID);
    const bool sealed = sealer.seal(datagram).has_value();
    if (message.empty() || (cipher == MediaCipher::Aes256Gcm && !aes256GcmAvailable())) {
        require(!sealed);
        return;
    }
    require(sealed);
    MediaOpener opener(cipher, harnessKey(), STREAM_ID);
    std::vector<uint8_t> replayed = datagram;
    const auto opened = opener.open(datagram);
    require(opened.has_value());
    require(std::equal(opened->inner.begin(), opened->inner.end(), message.begin(), message.end()));
    require(!opener.open(replayed));
    // An exact-size copy, so a decoder that reads past the message trips ASan.
    const std::vector<uint8_t> tight(opened->inner.begin(), opened->inner.end());
    decodeEvery(tight);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool ready = sodium_init() >= 0;
    require(ready);
    const std::span<const uint8_t> input(data, size);
    for (const MediaCipher cipher : {MediaCipher::ChaCha20Poly1305, MediaCipher::Aes256Gcm}) {
        openHostile(cipher, input);
        openAuthenticated(cipher, input);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_media_open", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_media_open", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
