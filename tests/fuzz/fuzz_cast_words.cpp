// SPDX-License-Identifier: LGPL-3.0-or-later

// What a device that has proven itself says, to a session that plays a picture on it: each
// text stands behind a byte that says who speaks and two of its length. Whatever it says,
// and whenever, the picture has one stream at most, and the session waits for something
// that lies ahead or for nothing at all.
#include "core/byte_order.h"
#include "core/cast/cast_session.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <variant>
#include <vector>

using namespace satellite::cast;

namespace {

constexpr size_t MOST_EFFECTS = 8; // of one event

// A broken invariant is a crash on purpose: that is the signal a fuzzer reports.
void require(bool ok) {
    if (!ok) std::abort();
}

class Picture {
  public:
    Picture() { begin(); }

    void hear(uint8_t speaker, std::string text) {
        if (session_.idle()) begin();
        constexpr unsigned KINDS = 8;
        switch (speaker % KINDS) {
        case 0:
            return heard(std::string(PLATFORM), PLATFORM_NAMESPACE, std::move(text));
        case 1:
            return heard(std::string(PLATFORM), CONNECTION_NAMESPACE, std::move(text));
        case 2:
            return heard(app_, DISH_NAMESPACE, std::move(text));
        case 3:
            return heard(app_, CONNECTION_NAMESPACE, std::move(text));
        case 4:
            now_ = std::max(now_ + 1, session_.wakeAt() == NEVER ? now_ : session_.wakeAt());
            take(TimePassed{});
            require(session_.wakeAt() > now_);
            return;
        case 5:
            return take(StreamAnswered{stream_, std::move(text)});
        case 6:
            return take(PlayAsked{text.empty()});
        default:
            return take(StopAsked{text.empty()});
        }
    }

  private:
    void begin() {
        take(PlayAsked{true});
        take(LinkUp{});
        take(ProofJudged{});
    }

    void heard(std::string source, std::string_view nameSpace, std::string text) {
        take(Heard{{std::move(source), "sender-7", std::string(nameSpace), std::move(text)}});
    }

    void take(const CastEvent& event) {
        const bool playing = session_.standing() != CastStanding::Off;
        const auto effects = session_.on(event, now_);
        require(effects.size() <= MOST_EFFECTS);
        for (const CastEffect& effect : effects) {
            if (std::holds_alternative<ReportEnd>(effect)) require(playing);
            std::visit([this](const auto& one) { follow(one); }, effect);
        }
        if (session_.idle()) require(session_.wakeAt() == NEVER && !hasStream_);
    }

    void follow(const Say& say) {
        const CastMessage& message = say.message;
        if (message.nameSpace == DISH_NAMESPACE) app_ = message.destination;
        const Bytes frame = encodeFrame(message);
        FrameReader reader;
        ByteView left(frame);
        if (!frame.empty()) require(reader.next(left) == message);
    }
    void follow(const TakeOffer& take) {
        require(!hasStream_ && !take.offer.stream.empty() && !take.offer.sdp.empty());
        hasStream_ = true;
        stream_ = take.offer.stream;
    }
    void follow(const TakeCandidate& take) {
        require(hasStream_ && take.candidate.stream == stream_);
    }
    void follow(const SetStreamSound&) { require(hasStream_); }
    void follow(const DropStream&) {
        require(hasStream_);
        hasStream_ = false;
    }
    template <typename Other> void follow(const Other&) {}

    CastSession session_{"sender-7"};
    TimeMs now_ = 0;
    bool hasStream_ = false;
    std::string stream_;
    std::string app_ = "none";
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Picture picture;
    std::span<const uint8_t> left(data, size);
    while (left.size() >= 3) {
        const uint8_t speaker = left[0];
        const size_t length =
            std::min<size_t>(satellite::readBE16(left.data() + 1), left.size() - 3);
        const auto text = left.subspan(3, length);
        picture.hear(speaker, std::string(text.begin(), text.end()));
        left = left.subspan(3 + length);
    }
    return 0;
}

#ifdef SATELLITE_FUZZ_STANDALONE
#include "standalone_driver.h"

int main(int argc, char** argv) {
    return satellite::test::runMain("fuzz_cast_words", [&] {
        return satellite::fuzz::replayAndSweep("fuzz_cast_words", LLVMFuzzerTestOneInput, argc,
                                               argv);
    });
}
#endif
