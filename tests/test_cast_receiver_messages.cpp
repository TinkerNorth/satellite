// SPDX-License-Identifier: LGPL-3.0-or-later
// The words between this PC and the Dish receiver on a Cast device. What the receiver says
// here is as it was recorded.
#include "core/cast/receiver_messages.h"
#include "core/json.h"
#include "test_util.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <variant>

using namespace satellite::cast;
using satellite::Json;

namespace {

void whatIsSaidIsWhatTheReceiverReads() {
    TEST("each request is the object the receiver expects");
    const struct {
        std::string said;
        const char* expected;
    } rows[] = {
        {statusRequest(5), R"({"type":"PING","requestId":"5"})"},
        {startRequest(8, true),
         R"({"type":"STREAM_START","mode":"webrtc-media","audio":true,"hintMs":0,"overlay":"off",)"
         R"("videoSyncDelayMs":0,"frameKeepalive":true,"requestId":"8"})"},
        {startRequest(9, false),
         R"({"type":"STREAM_START","mode":"webrtc-media","audio":false,"hintMs":0,"overlay":"off",)"
         R"("videoSyncDelayMs":0,"frameKeepalive":true,"requestId":"9"})"},
        {startRequest(12, true, StreamOverlayMode::Off,
                      satellite::screen::CaptureStrategy::Virtual),
         R"({"type":"STREAM_START","mode":"webrtc-media","audio":true,"hintMs":0,"overlay":"off",)"
         R"("videoSyncDelayMs":0,"frameKeepalive":true,"requestId":"12",)"
         R"("captureStrategy":"virtual"})"},
        {startRequest(13, false, StreamOverlayMode::Pinned,
                      satellite::screen::CaptureStrategy::Mirror),
         R"({"type":"STREAM_START","mode":"webrtc-media","audio":false,"hintMs":0,)"
         R"("overlay":"pinned","videoSyncDelayMs":0,"frameKeepalive":true,"requestId":"13",)"
         R"("captureStrategy":"mirror"})"},
        {overlayRequest(14, StreamOverlayMode::Pinned),
         R"({"type":"STREAM_OVERLAY","overlay":"pinned","requestId":"14"})"},
        {overlayRequest(15, StreamOverlayMode::Intro),
         R"({"type":"STREAM_OVERLAY","overlay":"intro","requestId":"15"})"},
        {overlayRequest(16, StreamOverlayMode::Off),
         R"({"type":"STREAM_OVERLAY","overlay":"off","requestId":"16"})"},
        {answerRequest(10, "s-1", "v=0\r\n"),
         R"({"type":"STREAM_ANSWER","sessionId":"s-1","sdp":"v=0\r\n","requestId":"10"})"},
        {candidateNotice("s-1", {"candidate:1 1 udp 2 192.0.2.7 9 typ host", "0", uint16_t{0}}),
         R"({"type":"STREAM_ICE","sessionId":"s-1","candidate":)"
         R"("candidate:1 1 udp 2 192.0.2.7 9 typ host","sdpMid":"0","sdpMLineIndex":0})"},
        {candidateNotice("s-1", {}),
         R"({"type":"STREAM_ICE","sessionId":"s-1","candidate":"","sdpMid":null,)"
         R"("sdpMLineIndex":null})"},
        {figuresRequest(11), R"({"type":"STREAM_STATS","requestId":"11"})"},
        {stopNotice(false), R"({"type":"STOP"})"},
        {stopNotice(true), R"({"type":"STOP","reason":"failed"})"},
        {stopNotice(StopReason::AppExited), R"({"type":"STOP","reason":"appExited"})"},
        {stopNotice(StopReason::Closed), R"({"type":"STOP","reason":"closed"})"},
        {stopNotice(StopReason::Stopped), R"({"type":"STOP","reason":"stopped"})"},
        {stopNotice(StopReason::Failed), R"({"type":"STOP","reason":"failed"})"},
    };
    for (const auto& row : rows) {
        EXPECT_TELLING(Json::parse(row.said, nullptr, false) == Json::parse(row.expected),
                       row.said);
    }

    TEST("stopReasonFor maps host EndReason cleanly between error and non-error Cast STOP reasons");
    EXPECT(stopReasonFor(satellite::screen::EndReason::AppExited) == StopReason::AppExited);
    EXPECT(stopReasonFor(satellite::screen::EndReason::Closed) == StopReason::Closed);
    EXPECT(stopReasonFor(satellite::screen::EndReason::Stopped) == StopReason::Stopped);
    EXPECT(stopReasonFor(satellite::screen::EndReason::TakenOver) == StopReason::Stopped);
    EXPECT(stopReasonFor(satellite::screen::EndReason::CaptureFailed) == StopReason::Failed);
    EXPECT(stopReasonFor(satellite::screen::EndReason::EncoderFailed) == StopReason::Failed);
    EXPECT(stopReasonFor(satellite::screen::EndReason::ViewerFailed) == StopReason::Failed);
    EXPECT(parseStreamOverlayMode("off") == StreamOverlayMode::Off);
    EXPECT(parseStreamOverlayMode("intro") == StreamOverlayMode::Intro);
    EXPECT(parseStreamOverlayMode("pinned") == StreamOverlayMode::Pinned);
    EXPECT(!parseStreamOverlayMode("unknown").has_value());
}

template <typename What>
What heard(const std::string& text, std::optional<uint32_t> requestId = std::nullopt) {
    const auto said = readReceiverSaid(text);
    const auto* const what = said ? std::get_if<What>(&said->what) : nullptr;
    const bool answers = said && said->requestId == requestId;
    EXPECT_TELLING(what != nullptr && answers, text);
    return what != nullptr ? *what : What{};
}

void aStatusIsReadInFull() {
    TEST("a status says the protocol, the screen, the stream and how the last one failed");
    const auto ready = heard<ReceiverStatus>(
        R"({"display":{"height":1080,"width":1920},"phase":"ready","protocol":1,"requestId":"5",)"
        R"("stream":null,"streamFailure":null,"type":"STATUS","version":"0.0.0"})",
        5);
    EXPECT_EQ(ready.protocol, 1);
    EXPECT(ready.display == ReceiverStatus::Size({1920, 1080}));
    EXPECT(!ready.stream && !ready.failure);

    const auto starting = heard<ReceiverStatus>(
        R"({"display":null,"phase":"streaming","protocol":1,"requestId":null,"stream":)"
        R"({"mode":"webrtc-media","sessionId":"s-1","stage":"starting"},"streamFailure":null,)"
        R"("type":"STATUS","version":"0.0.0"})");
    EXPECT(starting.stream == ReceiverStatus::Stream({"s-1", StreamStage::Starting}));
    EXPECT(!starting.display);

    const auto failed = heard<ReceiverStatus>(
        R"({"display":{"height":1080,"width":1920},"phase":"ready","protocol":1,"requestId":null,)"
        R"("stream":null,"streamFailure":{"message":null,"reason":"start-timeout",)"
        R"("sessionId":"s-1"},"type":"STATUS","version":"0.0.0"})");
    EXPECT(!failed.stream);
    EXPECT(failed.failure == ReceiverStatus::Failure({"s-1", StreamFault::StartTimeout}));
}

void aReceiverOlderThanTheProtocolSaysNone() {
    TEST("a receiver that does not say its protocol speaks none this PC knows");
    for (const char* const protocol :
         {"", R"("protocol":null,)", R"("protocol":"1",)", R"("protocol":1.5,)"}) {
        const auto status =
            heard<ReceiverStatus>("{" + std::string(protocol) + R"("type":"STATUS"})");
        EXPECT_TELLING(status.protocol < LEAST_PROTOCOL, protocol);
    }
    EXPECT(heard<ReceiverStatus>(R"({"protocol":2,"type":"STATUS"})").protocol >= LEAST_PROTOCOL);
}

void everyStageAndFaultHasItsWord() {
    TEST("every stage and every failure is known by the receiver's word for it");
    const struct {
        const char* word;
        std::optional<StreamStage> stage;
    } stages[] = {{"starting", StreamStage::Starting},
                  {"live", StreamStage::Live},
                  {"stalled", StreamStage::Stalled},
                  {"paused", StreamStage::Live}}; // newer than this PC: it is on, at least
    for (const auto& row : stages) {
        const auto status = heard<ReceiverStatus>(R"({"stream":{"sessionId":"s-2","stage":")" +
                                                  std::string(row.word) + R"("},"type":"STATUS"})");
        EXPECT_TELLING(status.stream && status.stream->stage == row.stage, row.word);
    }

    const struct {
        const char* word;
        StreamFault fault;
    } faults[] = {{"unsupported", StreamFault::Unsupported},
                  {"start-failed", StreamFault::StartFailed},
                  {"start-timeout", StreamFault::StartTimeout},
                  {"connection-failed", StreamFault::ConnectionFailed},
                  {"stall-timeout", StreamFault::StallTimeout},
                  {"decoder-failed", StreamFault::DecoderFailed},
                  {"sender-failed", StreamFault::SenderFailed},
                  {"sun-spots", StreamFault::Unknown}};
    std::set<std::string> texts;
    for (const auto& row : faults) {
        const auto status =
            heard<ReceiverStatus>(R"({"streamFailure":{"sessionId":"s-2","reason":")" +
                                  std::string(row.word) + R"("},"type":"STATUS"})");
        EXPECT_TELLING(status.failure && status.failure->fault == row.fault, row.word);
        texts.insert(streamFaultText(row.fault));
    }
    EXPECT_EQ(texts.size(), std::size(faults));
    EXPECT(texts.count("") == 0);
}

void anOfferAndItsCandidatesAreRead() {
    TEST("an offer carries its stream and its description, and candidates follow it");
    const auto offer = heard<StreamOffer>(
        R"({"requestId":"8","sdp":"v=0\r\no=- 57 2 IN IP4 127.0.0.1\r\n","sessionId":"s-1",)"
        R"("type":"STREAM_OFFER"})",
        8);
    EXPECT_EQ(offer.stream, std::string("s-1"));
    EXPECT_EQ(offer.sdp, std::string("v=0\r\no=- 57 2 IN IP4 127.0.0.1\r\n"));

    const auto one = heard<StreamCandidate>(
        R"({"candidate":"candidate:36 1 udp 21 5c945a76.local 54418 typ host","sdpMid":"0",)"
        R"("sdpMLineIndex":0,"sessionId":"s-1","type":"STREAM_ICE"})");
    EXPECT_EQ(one.stream, std::string("s-1"));
    EXPECT(one.candidate ==
           IceCandidate({"candidate:36 1 udp 21 5c945a76.local 54418 typ host", "0", uint16_t{0}}));
    const auto last =
        heard<StreamCandidate>(R"({"candidate":null,"sessionId":"s-1","type":"STREAM_ICE"})");
    EXPECT(last.candidate == IceCandidate{});
}

void figuresAreReadWhereThereAreAny() {
    TEST("figures are read where the receiver has them");
    const auto none = heard<StreamFigures>(
        R"({"metrics":{"channelsRefused":0,"codec":null,"decodeMs":null,"fps":null,)"
        R"("frameHeight":null,"framesDropped":null,"frameWidth":null,"jbDelayMs":null,)"
        R"("rafFps":60.03,"rttMs":null},"mode":"webrtc-media","requestId":"10",)"
        R"("sessionId":"s-1","state":"connecting","type":"STREAM_METRICS"})",
        10);
    EXPECT(none == StreamFigures{});
    EXPECT(heard<StreamFigures>(R"({"metrics":null,"requestId":"3","type":"STREAM_METRICS"})", 3) ==
           StreamFigures{});

    const auto some = heard<StreamFigures>(
        R"({"metrics":{"codec":"video/H264","decodeMs":4.25,"fps":59.9,"frameHeight":1080,)"
        R"("framesDecoded":1200,"framesDropped":3,"frameWidth":1920,"jbDelayMs":12,"rttMs":2.5},)"
        R"("requestId":"11","type":"STREAM_METRICS"})",
        11);
    const StreamFigures expected{59.9, 4.25, 12, 2.5, 3, 1920, 1080, "video/H264", 1200};
    EXPECT(some == expected);
}

void everyErrorHasItsCode() {
    TEST("every error is known by its code, and one that is not is still an error");
    const struct {
        const char* code;
        ReceiverFault fault;
    } rows[] = {{"invalid-command", ReceiverFault::InvalidCommand},
                {"not-owner", ReceiverFault::NotOwner},
                {"inactive-session", ReceiverFault::InactiveSession},
                {"probe-busy", ReceiverFault::ProbeBusy},
                {"probe-failed", ReceiverFault::ProbeFailed},
                {"unsupported", ReceiverFault::Unsupported},
                {"start-failed", ReceiverFault::StartFailed},
                {"engine-error", ReceiverFault::EngineError},
                {"start-refused", ReceiverFault::Unknown}};
    std::set<std::string> texts;
    for (const auto& row : rows) {
        const auto fault =
            heard<ReceiverFault>(R"({"code":")" + std::string(row.code) +
                                     R"(","message":"no","requestId":"6","type":"ERROR"})",
                                 6);
        EXPECT_TELLING(fault == row.fault, row.code);
        texts.insert(receiverFaultText(row.fault));
    }
    EXPECT_EQ(texts.size(), std::size(rows));
    EXPECT(heard<ReceiverFault>(R"({"type":"ERROR"})") == ReceiverFault::Unknown);
}

void aStrangeRequestIdIsNoneOfOurs() {
    TEST("an answer to a request this PC never made answers nothing");
    for (const char* const id : {"null", "7", R"("")", R"("x")", R"("7x")", R"("-7")", R"("07 ")",
                                 R"("99999999999")", "[]"}) {
        heard<ReceiverStatus>(R"({"requestId":)" + std::string(id) + R"(,"type":"STATUS"})");
    }
}

void whatIsNothingSaysNothing() {
    TEST("what this PC does not act on, or cannot read, says nothing");
    for (const char* const text :
         {"", "{", "null", "[]", "{}", R"({"type":["STATUS"]})", R"({"type":"CAPABILITIES"})",
          R"({"sessionId":"s-1","type":"STREAM_ACK"})", R"({"type":"STREAM_OFFER"})",
          R"({"type":"STREAM_OFFER","sessionId":"s-1"})", R"({"type":"STREAM_OFFER","sdp":"v=0"})",
          R"({"type":"STREAM_ICE","candidate":"candidate:1"})",
          R"({"type":"STREAM_ICE","sessionId":"s-1","candidate":7})"}) {
        EXPECT_TELLING(!readReceiverSaid(text).has_value(), text);
    }
}

void numbersThatDoNotFitAreNone() {
    TEST("a number that no screen or stream has is no number");
    const auto figures = heard<StreamFigures>(
        R"({"metrics":{"fps":"60","frameWidth":-1,"frameHeight":99999999999,"framesDropped":-2,)"
        R"("decodeMs":[]},"type":"STREAM_METRICS"})");
    EXPECT(figures == StreamFigures{});
    EXPECT(!heard<ReceiverStatus>(R"({"display":{"width":0,"height":5},"type":"STATUS"})").display);
    EXPECT(
        !heard<ReceiverStatus>(R"({"display":{"width":-3,"height":5},"type":"STATUS"})").display);
    const auto far = heard<StreamCandidate>(
        R"({"candidate":"c","sdpMid":7,"sdpMLineIndex":65536,"sessionId":"s","type":"STREAM_ICE"})");
    EXPECT(!far.candidate.mid && !far.candidate.line);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_receiver_messages", [] {
        whatIsSaidIsWhatTheReceiverReads();
        aStatusIsReadInFull();
        aReceiverOlderThanTheProtocolSaysNone();
        everyStageAndFaultHasItsWord();
        anOfferAndItsCandidatesAreRead();
        figuresAreReadWhereThereAreAny();
        everyErrorHasItsCode();
        aStrangeRequestIdIsNoneOfOurs();
        whatIsNothingSaysNothing();
        numbersThatDoNotFitAreNone();
    });
}
