// SPDX-License-Identifier: LGPL-3.0-or-later
// The bytes on the link to a Cast device: protobuf's fields, the message they make,
// and how a stream is cut into messages.
#include "cast_test_support.h"

#include "core/cast/cast_message.h"
#include "test_util.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;

namespace {

CastMessage textMessage(std::string text) {
    return {.source = "s", .destination = "d", .nameSpace = "ns", .payload = std::move(text)};
}

CastMessage bytesMessage(Bytes bytes) {
    return {.source = "s", .destination = "d", .nameSpace = "ns", .payload = std::move(bytes)};
}

// Version 0, source "s", destination "d", namespace "ns"; then the hex of the rest.
Bytes enveloped(std::string_view rest) {
    return fromHex("0800 120173 1a0164 22026e73") + fromHex(rest);
}

void aMessageHasExactlyTheseBytes() {
    TEST("a message has exactly these bytes");
    EXPECT_EQ(toHex(encodeCastMessage(textMessage("{}"))), toHex(enveloped("2800 32027b7d")));
    EXPECT_EQ(toHex(encodeCastMessage(bytesMessage({1, 0, 255}))),
              toHex(enveloped("2801 3a030100ff")));
    EXPECT_EQ(toHex(encodeFrame(textMessage("{}"))),
              toHex(fromHex("00000012") + enveloped("2800 32027b7d")));
}

void aLongPayloadHasItsLengthInTwoBytesOrMore() {
    TEST("a long payload has its length in as many bytes as it takes");
    const Bytes body = encodeCastMessage(textMessage(std::string(300, 'x')));
    const Bytes front = enveloped("2800 32ac02");
    EXPECT_EQ(toHex(ByteView(body).first(front.size())), toHex(front));
    EXPECT_EQ(body.size(), front.size() + 300);
}

void whatIsWrittenIsReadBack() {
    TEST("what is written is read back");
    const std::vector<CastMessage> messages = {
        textMessage(R"({"type":"PING"})"),
        textMessage(""),
        bytesMessage({}),
        bytesMessage(Bytes(4000, 0x80)),
        textMessage(std::string(60'000, 'a')),
        {.source = "", .destination = "", .nameSpace = "", .payload = std::string("\0\xFF", 2)},
    };
    for (const CastMessage& message : messages) {
        const auto back = decodeCastMessage(encodeCastMessage(message));
        EXPECT(back.has_value());
        EXPECT(back == message);
    }
}

void whatThisSenderDoesNotKnowIsPassedOver() {
    TEST("a field this sender does not know is passed over");
    const Bytes payload = fromHex("2800 32027b7d");
    const struct {
        const char* what;
        const char* bytes;
    } unknown[] = {
        {"a number", "48 9601"},
        {"eight bytes", "51 0102030405060708"},
        {"bytes", "5a 03aabbcc"},
        {"four bytes", "55 01020304"},
        {"the largest field number", "fa ff ff ff 0f 01 aa"},
        {"a number of ten bytes", "48 ffffffffffffffffff 01"},
    };
    for (const auto& field : unknown) {
        const Bytes extra = fromHex(field.bytes);
        for (const Bytes& body : {extra + enveloped("") + payload, enveloped("") + extra + payload,
                                  enveloped("") + payload + extra}) {
            EXPECT_TELLING(decodeCastMessage(body) == textMessage("{}"), field.what);
        }
    }
}

void aFieldGivenTwiceHasItsLastValue() {
    TEST("a field given twice has its last value");
    EXPECT(decodeCastMessage(fromHex("120178") + enveloped("2800 320178 32027b7d")) ==
           textMessage("{}"));
}

void aPayloadThatIsMissingIsEmpty() {
    TEST("a payload that is missing is an empty one");
    EXPECT(decodeCastMessage(enveloped("2800")) == textMessage(""));
    EXPECT(decodeCastMessage(enveloped("2801")) == bytesMessage({}));
}

void theFourVersionsAreTaken() {
    TEST("the four versions of the protocol are taken, and no other");
    for (const auto& [version, taken] : {std::pair{"00", true}, std::pair{"03", true},
                                         std::pair{"04", false}, std::pair{"ffffffff0f", false}}) {
        const Bytes rest = fromHex("120173 1a0164 22026e73 2800 32027b7d");
        const auto message = decodeCastMessage(fromHex("08") + fromHex(version) + rest);
        EXPECT_TELLING(message.has_value() == taken, version);
    }
}

void whatIsNoMessageIsRefused() {
    TEST("what is no message is refused");
    const struct {
        const char* what;
        Bytes bytes;
    } bodies[] = {
        {"nothing at all", fromHex("")},
        {"no version", fromHex("120173 1a0164 22026e73 2800")},
        {"no source", fromHex("0800 1a0164 22026e73 2800")},
        {"no destination", fromHex("0800 120173 22026e73 2800")},
        {"no namespace", fromHex("0800 120173 1a0164 2800")},
        {"no payload type", enveloped("32027b7d")},
        {"a payload type of 2", enveloped("2802")},
        {"text that ends early", fromHex("0800 12056162")},
        {"text with no length", fromHex("0800 12")},
        {"a length of 2 to the 63", fromHex("0800 12 80808080808080808001 61")},
        {"a length one past the end", enveloped("2800 32037b7d")},
        {"a number that never ends", enveloped("2800 48 ff")},
        {"a number of eleven bytes", enveloped("2800 48 ffffffffffffffffffff 01")},
        {"a number above 64 bits", enveloped("2800 48 ffffffffffffffffff 02")},
        {"a field number above 29 bits", enveloped("2800 88 80 80 80 10 01")},
        {"field number 0", enveloped("2800 02 00")},
        {"four bytes that end early", enveloped("2800 55 010203")},
        {"eight bytes that end early", enveloped("2800 51 01020304050607")},
        {"a group", enveloped("2800 4b 4c")},
        {"the end of a group", enveloped("2800 4c")},
        {"a wire type of 6", enveloped("2800 4e")},
        {"a wire type of 7", enveloped("2800 4f")},
        {"a version that is bytes", fromHex("0a0100 120173 1a0164 22026e73 2800")},
        {"a source that is a number", fromHex("0800 1001 1a0164 22026e73 2800")},
        {"a payload type that is bytes", enveloped("2a0100")},
        {"a text payload that is a number", enveloped("2800 3001")},
        {"a payload of bytes that is a number", enveloped("2801 3801")},
    };
    for (const auto& body : bodies) {
        EXPECT_TELLING(!decodeCastMessage(body.bytes).has_value(), body.what);
    }
}

// Reads `stream` in steps of `step` bytes, as a socket might give it.
std::vector<CastMessage> readInSteps(FrameReader& reader, const Bytes& stream, size_t step) {
    std::vector<CastMessage> out;
    for (size_t at = 0; at < stream.size(); at += step) {
        ByteView received = ByteView(stream).subspan(at, std::min(step, stream.size() - at));
        while (auto message = reader.next(received)) out.push_back(*message);
        EXPECT(received.empty() || reader.broken());
    }
    return out;
}

void aStreamIsCutIntoMessagesHoweverItArrives() {
    TEST("a stream is cut into its messages however it arrives");
    const std::vector<CastMessage> sent = {textMessage("{}"), bytesMessage({1, 2, 3}),
                                           textMessage(std::string(1000, 'x'))};
    Bytes stream;
    for (const CastMessage& message : sent) stream = stream + encodeFrame(message);
    for (size_t step = 1; step <= stream.size(); step = step < 40 ? step + 1 : step * 2) {
        FrameReader reader;
        EXPECT_TELLING(readInSteps(reader, stream, step) == sent, "in steps of " << step);
        EXPECT(!reader.broken());
    }
    FrameReader reader;
    EXPECT(readInSteps(reader, stream, stream.size()) == sent);
}

Bytes frameOf(uint32_t length, const Bytes& body) {
    Bytes header(FRAME_HEADER_SIZE);
    satellite::bits::storeBe32(header.data(), length);
    return header + body;
}

// A message whose body has exactly `size` bytes.
CastMessage messageOfSize(size_t size) {
    CastMessage message = textMessage(std::string(size - 18, 'x'));
    const size_t over = encodeCastMessage(message).size() - size;
    message.payload = std::string(size - 18 - over, 'x');
    return message;
}

void aLengthNobodySendsBreaksTheStream() {
    TEST("a length that no message has breaks the stream for good");
    const Bytes good = encodeFrame(textMessage("{}"));
    for (const uint32_t length : {0U, 65'537U, 0x7FFFFFFFU, 0xFFFFFFFFU}) {
        FrameReader reader;
        const std::vector<CastMessage> read =
            readInSteps(reader, good + frameOf(length, {}) + good, 7);
        EXPECT_EQ(read.size(), size_t{1});
        EXPECT(reader.broken());
        ByteView more(good);
        EXPECT(!reader.next(more).has_value());
        EXPECT_EQ(more.size(), good.size());
    }
}

void theLongestMessageIsTaken() {
    TEST("the longest message is taken, and one byte more is not sent or read");
    const CastMessage longest = messageOfSize(MAX_MESSAGE_SIZE);
    const Bytes frame = encodeFrame(longest);
    EXPECT_EQ(frame.size(), MAX_MESSAGE_SIZE + FRAME_HEADER_SIZE);
    FrameReader reader;
    const std::vector<CastMessage> read = readInSteps(reader, frame, 1000);
    EXPECT(read == std::vector{longest});
    EXPECT(encodeFrame(messageOfSize(MAX_MESSAGE_SIZE + 1)).empty());
}

void aFrameThatHoldsNoMessageBreaksTheStream() {
    TEST("a frame that holds no message breaks the stream");
    FrameReader reader;
    const Bytes good = encodeFrame(textMessage("{}"));
    EXPECT(readInSteps(reader, frameOf(3, {1, 2, 3}) + good, 100).empty());
    EXPECT(reader.broken());
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_message", [] {
        aMessageHasExactlyTheseBytes();
        aLongPayloadHasItsLengthInTwoBytesOrMore();
        whatIsWrittenIsReadBack();
        whatThisSenderDoesNotKnowIsPassedOver();
        aFieldGivenTwiceHasItsLastValue();
        aPayloadThatIsMissingIsEmpty();
        theFourVersionsAreTaken();
        whatIsNoMessageIsRefused();
        aStreamIsCutIntoMessagesHoweverItArrives();
        aLengthNobodySendsBreaksTheStream();
        theLongestMessageIsTaken();
        aFrameThatHoldsNoMessageBreaksTheStream();
    });
}
