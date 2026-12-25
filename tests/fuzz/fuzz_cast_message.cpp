// SPDX-License-Identifier: LGPL-3.0-or-later

// What a Cast device sends, cut into messages: the same ones however the bytes arrive,
// each the same after it is written and read again, and nothing after the first that is
// none.
#include "core/cast/cast_message.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

using namespace satellite::cast;

namespace {

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

struct Read {
    std::vector<CastMessage> messages;
    bool broken = false;
    bool operator==(const Read&) const = default;
};

Read readInSteps(ByteView stream, size_t step) {
    Read out;
    FrameReader reader;
    for (size_t at = 0; at < stream.size(); at += step) {
        ByteView received = stream.subspan(at, std::min(step, stream.size() - at));
        while (auto message = reader.next(received)) out.messages.push_back(*message);
        require(received.empty() || reader.broken());
    }
    out.broken = reader.broken();
    return out;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const ByteView stream(data, size);
    const Read whole = readInSteps(stream, size + 1);
    require(whole == readInSteps(stream, 1));
    require(whole == readInSteps(stream, 7));
    for (const CastMessage& message : whole.messages) {
        require(decodeCastMessage(encodeCastMessage(message)) == message);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_cast_message", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_cast_message", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
