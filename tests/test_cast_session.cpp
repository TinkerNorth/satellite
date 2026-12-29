// SPDX-License-Identifier: LGPL-3.0-or-later
// A picture on a Cast device from the first connection to the last word, as a script: what
// happens, and what this PC does about it, one word for each thing.
#include "core/cast/cast_session.h"
#include "core/json.h"
#include "test_util.h"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace satellite::cast;
using satellite::Json;
using satellite::jsonStr;

namespace {

// ---- What the device says -----------------------------------------------------------

CastEvent fromTv(std::string_view nameSpace, std::string text) {
    return Heard{{std::string(PLATFORM), "sender-7", std::string(nameSpace), std::move(text)}};
}

CastEvent fromApp(std::string_view nameSpace, std::string text,
                  const std::string& transport = "web-1") {
    return Heard{{transport, "*", std::string(nameSpace), std::move(text)}};
}

CastEvent apps(const std::string& list) {
    return fromTv(PLATFORM_NAMESPACE,
                  R"({"type":"RECEIVER_STATUS","status":{"applications":[)" + list + "]}}");
}

CastEvent dishRuns(const std::string& session = "1", bool speaks = true) {
    const std::string space = R"({"name":"urn:x-cast:com.tinkernorth.dish"})";
    return apps(R"({"appId":"504F4E7F","sessionId":")" + session + R"(","transportId":"web-)" +
                session + R"(","namespaces":[)" + (speaks ? space : "") + "]}");
}

CastEvent nothingRuns() { return apps(""); }
CastEvent homeScreen() {
    return apps(R"({"appId":"E8C28D3C","isIdleScreen":true,"sessionId":"h","transportId":"h"})");
}
CastEvent anotherAppRuns() {
    return apps(R"({"appId":"CC1AD845","isIdleScreen":false,"sessionId":"m","transportId":"m"})");
}

const char* const NONE = "null";

std::string stream(const std::string& name, const std::string& stage) {
    return R"({"mode":"webrtc-media","sessionId":")" + name + R"(","stage":")" + stage + R"("})";
}
std::string failure(const std::string& name, const std::string& reason) {
    return R"({"message":null,"sessionId":")" + name + R"(","reason":")" + reason + R"("})";
}
CastEvent status(const std::string& on = NONE, const std::string& failed = NONE,
                 const std::string& protocol = "1") {
    return fromApp(DISH_NAMESPACE, R"({"type":"STATUS","requestId":null,"protocol":)" + protocol +
                                       R"(,"display":{"width":1920,"height":1080},"stream":)" + on +
                                       R"(,"streamFailure":)" + failed + "}");
}

CastEvent appCloses() { return fromApp(CONNECTION_NAMESPACE, std::string(CLOSE)); }

// ---- What this PC does --------------------------------------------------------------

struct Words {
    std::string operator()(const OpenLink&) const { return "open"; }
    std::string operator()(const ChallengeDevice&) const { return "challenge"; }
    std::string operator()(const JudgeProof&) const { return "judge"; }
    std::string operator()(const CloseLink&) const { return "close"; }
    std::string operator()(const TakeOffer& take) const {
        return "offer:" + take.offer.stream + (take.sound ? "+sound" : "");
    }
    std::string operator()(const TakeCandidate&) const { return "candidate"; }
    std::string operator()(const SetStreamSound& set) const {
        return set.sound ? "sound:on" : "sound:off";
    }
    std::string operator()(const DropStream&) const { return "drop"; }
    std::string operator()(const ReportEnd& ended) const {
        EXPECT(ended.why != nullptr && *ended.why != '\0');
        return std::string("ended:") + satellite::screen::endReasonName(ended.reason);
    }
    std::string operator()(const Say& say) const {
        const CastMessage& message = say.message;
        const Json body = Json::parse(*message.text(), nullptr, false);
        const std::string type = jsonStr(body, "type");
        const bool beats = message.nameSpace == HEARTBEAT_NAMESPACE;
        EXPECT_EQ(message.source, std::string(beats ? "sender-0" : "sender-7"));
        if (message.destination != PLATFORM) {
            const std::string reason = jsonStr(body, "reason");
            const std::string overlay = jsonStr(body, "overlay");
            return message.destination + ":" + type +
                   (satellite::jsonBool(body, "audio") ? "+sound" : "") +
                   (type == "STREAM_OVERLAY" && !overlay.empty() ? "=" + overlay : "") +
                   (!reason.empty() ? "+" + reason : "");
        }
        return "tv:" + type;
    }
};

enum class Place : uint8_t {
    Connecting,
    Proving,
    Looking,
    Launching,
    Joining,
    Starting,
    Offered,
    Live,
    Lingering,
    Stopping,
};
constexpr std::pair<Place, const char*> PLACES[] = {
    {Place::Connecting, "connecting"}, {Place::Proving, "proving"}, {Place::Looking, "looking"},
    {Place::Launching, "launching"},   {Place::Joining, "joining"}, {Place::Starting, "starting"},
    {Place::Offered, "offered"},       {Place::Live, "live"},       {Place::Lingering, "lingering"},
    {Place::Stopping, "stopping"},
};
std::string nameOf(Place place) {
    for (const auto& [one, name] : PLACES) {
        if (one == place) return name;
    }
    return "?";
}

class Story {
  public:
    explicit Story(bool sound = true) : sound_(sound) {}

    std::string on(const CastEvent& event) {
        const auto effects = session_.on(event, now_);
        std::string out;
        for (const CastEffect& effect : effects) {
            const std::string word = std::visit(Words{}, effect);
            out += (out.empty() ? "" : " ") + word;
            note(effect);
        }
        return out;
    }

    // Wakes when the session wants to for this long, and tells all it did.
    std::string wait(TimeMs forMs) {
        const TimeMs end = now_ + forMs;
        std::string out;
        int wakes = 0;
        while (session_.wakeAt() <= end && wakes < 1000) {
            wakes++;
            now_ = std::max(now_, session_.wakeAt());
            const std::string did = on(TimePassed{});
            EXPECT_TELLING(session_.wakeAt() > now_, "it wakes on for one moment: " << did);
            if (!did.empty()) out += (out.empty() ? "" : " ") + did;
        }
        now_ = end;
        return out;
    }
    // The same on a link where the device goes on answering.
    std::string waitWithTv(TimeMs forMs) {
        std::string out;
        for (TimeMs left = forMs; left > 0; left -= SECOND) {
            const std::string did = wait(std::min(left, SECOND));
            on(fromTv(HEARTBEAT_NAMESPACE, std::string(PONG)));
            if (!did.empty()) out += (out.empty() ? "" : " ") + did;
        }
        return out;
    }

    CastEvent offer(const std::string& name) const {
        return fromApp(DISH_NAMESPACE,
                       R"({"type":"STREAM_OFFER","sdp":"v=0","sessionId":")" + name +
                           R"(","requestId":")" + startId_ + R"("})",
                       "web-" + app_);
    }
    CastEvent error(const std::string& code, const std::string& requestId) const {
        return fromApp(DISH_NAMESPACE, R"({"type":"ERROR","message":"","code":")" + code +
                                           R"(","requestId":")" + requestId + R"("})");
    }

    // On to where a test begins, the shortest way.
    Story& to(Place place) {
        const std::pair<Place, CastEvent> way[] = {
            {Place::Connecting, PlayAsked{sound_}}, {Place::Proving, LinkUp{}},
            {Place::Looking, ProofJudged{}},        {Place::Launching, nothingRuns()},
            {Place::Joining, dishRuns()},           {Place::Starting, status()},
        };
        for (const auto& [reached, event] : way) {
            on(event);
            if (reached == place) return *this;
        }
        on(offer("s-1"));
        if (place == Place::Offered) return *this;
        on(status(stream("s-1", "live")));
        if (place == Place::Lingering) on(status(NONE, failure("s-1", "unsupported")));
        if (place == Place::Stopping) on(StopAsked{});
        return *this;
    }

    const CastSession& session() const { return session_; }
    CastTrouble trouble() const { return trouble_; } // of the end that was reported last
    const std::string& startId() const { return startId_; }
    const std::string& answerId() const { return answerId_; }

  private:
    void note(const CastEffect& effect) {
        if (const auto* const ended = std::get_if<ReportEnd>(&effect)) trouble_ = ended->trouble;
        const auto* const say = std::get_if<Say>(&effect);
        if (say == nullptr || say->message.nameSpace != DISH_NAMESPACE) return;
        const Json body = Json::parse(*say->message.text(), nullptr, false);
        if (jsonStr(body, "type") == "STREAM_START") startId_ = jsonStr(body, "requestId");
        if (jsonStr(body, "type") == "STREAM_ANSWER") answerId_ = jsonStr(body, "requestId");
        app_ = say->message.destination.substr(std::string_view("web-").size());
    }

    bool sound_;
    CastSession session_{"sender-7"};
    TimeMs now_ = 100 * SECOND;
    std::string startId_;
    std::string answerId_;
    std::string app_ = "1";
    CastTrouble trouble_{};
};

// What a session does about one event wherever it stands.
struct Everywhere {
    const char* connecting;
    const char* proving;
    const char* looking;
    const char* launching;
    const char* joining;
    const char* starting;
    const char* offered;
    const char* live;
    const char* lingering;
    const char* stopping;
};

void expectEverywhere(const char* what, const CastEvent& event, const Everywhere& expected) {
    const char* const rows[] = {expected.connecting, expected.proving, expected.looking,
                                expected.launching,  expected.joining, expected.starting,
                                expected.offered,    expected.live,    expected.lingering,
                                expected.stopping};
    for (size_t i = 0; i < std::size(PLACES); i++) {
        Story story;
        story.to(PLACES[i].first);
        const std::string did = story.on(event);
        EXPECT_TELLING(did == rows[i], what << " while " << PLACES[i].second << ": \"" << did
                                            << "\", not \"" << rows[i] << "\"");
    }
}

// ---- The way it should go -----------------------------------------------------------

void aPictureStartsStepByStep() {
    TEST("a picture starts step by step, and nothing is skipped");
    Story story;
    const auto answered = StreamAnswered{"s-1", "v=0"};
    const auto candidate = CandidateFound{"s-1", {"candidate:1", "0", uint16_t{0}}};
    const auto theirs =
        fromApp(DISH_NAMESPACE, R"({"type":"STREAM_ICE","sessionId":"s-1","candidate":"c"})");
    const auto proof =
        Heard{{std::string(PLATFORM), "sender-0", std::string(AUTH_NAMESPACE), Bytes{1, 2, 3}}};
    EXPECT_EQ(story.on(PlayAsked{true}), std::string("open"));
    EXPECT_EQ(story.on(LinkUp{}), std::string("challenge"));
    EXPECT_EQ(story.on(proof), std::string("judge"));
    EXPECT_EQ(story.on(ProofJudged{}), std::string("tv:CONNECT tv:GET_STATUS"));
    EXPECT_EQ(story.on(nothingRuns()), std::string("tv:LAUNCH"));
    EXPECT_EQ(story.on(dishRuns()), std::string("web-1:CONNECT web-1:PING"));
    EXPECT_EQ(story.on(status()), std::string("web-1:STREAM_START+sound"));
    EXPECT(story.session().standing() == CastStanding::Starting);
    EXPECT_EQ(story.on(status(stream("s-1", "starting"))), std::string());
    EXPECT_EQ(story.on(story.offer("s-1")), std::string("offer:s-1+sound"));
    EXPECT_EQ(story.on(answered), std::string("web-1:STREAM_ANSWER"));
    EXPECT_EQ(story.on(candidate), std::string("web-1:STREAM_ICE"));
    EXPECT_EQ(story.on(theirs), std::string("candidate"));
    EXPECT_EQ(story.on(status(stream("s-1", "live"))), std::string());
    EXPECT(story.session().standing() == CastStanding::Showing);
    EXPECT(story.session().display() == ReceiverStatus::Size({1920, 1080}));
    EXPECT_EQ(story.on(StopAsked{}), std::string("drop web-1:STOP tv:STOP"));
    EXPECT_EQ(story.on(appCloses()), std::string("tv:CLOSE close"));
    EXPECT(story.session().idle() && story.session().wakeAt() == NEVER);
}

void figuresAreAskedForWhileItPlays() {
    TEST("while it plays the device is asked how it does, every five seconds");
    Story story;
    story.to(Place::Live);
    const std::string did = story.waitWithTv(20 * SECOND);
    EXPECT_EQ(did, std::string("web-1:STREAM_STATS web-1:STREAM_STATS web-1:STREAM_STATS "
                               "web-1:STREAM_STATS"));
    story.on(fromApp(DISH_NAMESPACE,
                     R"({"type":"STREAM_METRICS","requestId":"9","metrics":{"fps":60}})"));
    EXPECT(story.session().figures().framesPerSecond == 60);
}

void nothingIsKeptOfAPictureThatIsOver() {
    TEST("figures go with their stream, and the size of a TV with its link");
    Story story;
    story.to(Place::Live);
    story.on(fromApp(DISH_NAMESPACE,
                     R"({"type":"STREAM_METRICS","requestId":"9","metrics":{"fps":60}})"));
    story.on(PlayAsked{true});
    EXPECT(!story.session().figures().framesPerSecond);
    EXPECT(story.session().display().has_value());
    story.on(LinkDown{});
    EXPECT(!story.session().display());
}

void aStallIsShownAndForgiven() {
    TEST("a picture that stands still is said to, and goes on when it does");
    Story story;
    story.to(Place::Live);
    EXPECT_EQ(story.on(status(stream("s-1", "stalled"))), std::string());
    EXPECT(story.session().standing() == CastStanding::Stalled);
    EXPECT_EQ(story.on(status(stream("s-1", "live"))), std::string());
    EXPECT(story.session().standing() == CastStanding::Showing);
}

// ---- The proof ----------------------------------------------------------------------

void nothingIsSaidToADeviceThatIsNotProven() {
    TEST("until a device has proven what it is, it is told nothing but that this PC lives, and "
         "only when it asks");
    Story story;
    story.to(Place::Proving);
    for (const CastEvent& event :
         {dishRuns(), nothingRuns(), status(), appCloses(), story.offer("s-1"),
          fromTv(CONNECTION_NAMESPACE, std::string(CLOSE)), fromTv(AUTH_NAMESPACE, "{}"),
          CastEvent(TimePassed{})}) {
        EXPECT_EQ(story.on(event), std::string());
    }
    EXPECT_EQ(story.on(fromTv(HEARTBEAT_NAMESPACE, std::string(PING))), std::string("tv:PONG"));
    const std::pair<std::string_view, std::string_view> elsewhere[] = {
        {PLATFORM, PLATFORM_NAMESPACE}, {"web-1", AUTH_NAMESPACE}};
    for (const auto& [source, space] : elsewhere) {
        const CastMessage bytes{std::string(source), "sender-0", std::string(space), Bytes{1}};
        EXPECT_EQ(story.on(Heard{bytes}), std::string());
    }

    for (int fault = 1; fault <= static_cast<int>(AuthFault::Signature); fault++) {
        Story failing;
        failing.to(Place::Proving);
        EXPECT_EQ(failing.on(ProofJudged{static_cast<AuthFault>(fault)}),
                  std::string("ended:viewerFailed close"));
        EXPECT(failing.session().idle());
    }
}

void aDeviceThatDoesNotAnswerIsNotProven() {
    TEST("a device that does not answer the challenge within ten seconds has not proven it, "
         "silent or not");
    for (const bool talks : {false, true}) {
        Story story;
        story.to(Place::Proving);
        if (talks) story.on(fromTv(HEARTBEAT_NAMESPACE, std::string(PING)));
        EXPECT_EQ(story.wait((10 * SECOND) - 1), std::string());
        EXPECT_EQ(story.wait(1), std::string("ended:viewerFailed close"));
    }

    TEST("once it has proven it, it is asked whether it lives like any other");
    Story proven;
    proven.to(Place::Looking);
    EXPECT_EQ(proven.wait((5 * SECOND) - 1), std::string());
    EXPECT_EQ(proven.wait(1), std::string("tv:PING"));
    EXPECT_EQ(proven.wait(5 * SECOND), std::string("ended:viewerLost close"));
}

// ---- The link -----------------------------------------------------------------------

void aLinkThatGoesEndsThePicture() {
    TEST("a link that drops ends the picture as lost, at once and wherever it stands");
    const char* const ended = "ended:viewerLost close";
    const char* const dropped = "drop ended:viewerLost close";
    expectEverywhere(
        "the link drops", LinkDown{},
        {ended, ended, ended, ended, ended, ended, dropped, dropped, "close", "close"});
    expectEverywhere("the device closes it", fromTv(CONNECTION_NAMESPACE, std::string(CLOSE)),
                     {"", "", ended, ended, ended, ended, dropped, dropped, "close", "close"});
}

void aDeviceThatCannotBeReachedIsLost() {
    TEST("a device that cannot be reached within ten seconds is lost");
    Story story;
    story.to(Place::Connecting);
    EXPECT_EQ(story.wait((10 * SECOND) - 1), std::string());
    EXPECT_EQ(story.wait(1), std::string("ended:viewerLost close"));
}

void aSilentDeviceIsLost() {
    TEST("a device that says nothing is asked after five seconds and lost after ten");
    Story story;
    story.to(Place::Live);
    EXPECT_EQ(story.wait(SECOND), std::string());
    story.on(fromTv(HEARTBEAT_NAMESPACE, std::string(PONG)));
    EXPECT_EQ(story.wait((5 * SECOND) - 1), std::string("web-1:STREAM_STATS"));
    EXPECT_EQ(story.wait(1), std::string("tv:PING"));
    EXPECT_EQ(story.wait((5 * SECOND) - 1), std::string("web-1:STREAM_STATS"));
    EXPECT_EQ(story.wait(1), std::string("drop ended:viewerLost close"));
}

void aHeartbeatIsAnswered() {
    TEST("a device that asks whether this PC lives is answered, wherever the picture stands");
    const char* const pong = "tv:PONG";
    expectEverywhere("PING", fromTv(HEARTBEAT_NAMESPACE, std::string(PING)),
                     {"", pong, pong, pong, pong, pong, pong, pong, pong, pong});
}

// ---- Starting the receiver ----------------------------------------------------------

void aReceiverThatRunsIsNotLaunched() {
    TEST("a receiver that runs already is joined, and one that is not is launched");
    const struct {
        const char* what;
        CastEvent runs;
        const char* did;
    } rows[] = {
        {"the receiver", dishRuns(), "web-1:CONNECT web-1:PING"},
        {"nothing", nothingRuns(), "tv:LAUNCH"},
        {"the TV's own screen", homeScreen(), "tv:LAUNCH"},
        {"another app", anotherAppRuns(), "tv:LAUNCH"},
    };
    for (const auto& row : rows) {
        Story story;
        story.to(Place::Looking);
        EXPECT_TELLING(story.on(row.runs) == row.did, row.what);
    }
}

void aLaunchCanEndInMoreWaysThanOne() {
    TEST("a launch waits for the TV, and for a person who is asked, and can be refused");
    const auto wait = fromTv(PLATFORM_NAMESPACE,
                             R"({"type":"LAUNCH_STATUS","status":"USER_PENDING_AUTHORIZATION"})");
    const auto fails =
        fromTv(PLATFORM_NAMESPACE, R"({"type":"LAUNCH_ERROR","reason":"NOT_FOUND"})");
    const auto refused =
        fromTv(PLATFORM_NAMESPACE, R"({"type":"LAUNCH_ERROR","extendedError":"USER_NOT_ALLOWED"})");
    const auto invalid = fromTv(PLATFORM_NAMESPACE, R"({"type":"INVALID_REQUEST"})");
    const struct {
        const char* what;
        CastEvent event;
        const char* did;
    } rows[] = {
        {"another app is still there", anotherAppRuns(), ""},
        {"nothing runs yet", nothingRuns(), ""},
        {"it fails", fails, "ended:viewerFailed tv:CLOSE close"},
        {"a person refuses it", refused, "ended:stopped tv:CLOSE close"},
        {"the device does not know it", invalid, "ended:viewerFailed tv:CLOSE close"},
    };
    for (const auto& row : rows) {
        Story story;
        story.to(Place::Launching);
        const std::string did = story.on(row.event);
        EXPECT_TELLING(did == row.did, row.what << ": " << did);
    }

    Story deaf; // it does not even say what runs on it
    deaf.to(Place::Looking);
    EXPECT_EQ(deaf.on(invalid), std::string("ended:viewerFailed tv:CLOSE close"));

    Story slow;
    slow.to(Place::Launching);
    EXPECT_EQ(slow.waitWithTv((30 * SECOND) - 1), std::string());
    EXPECT_EQ(slow.wait(1), std::string("ended:viewerFailed"));
    Story asked;
    asked.to(Place::Launching);
    asked.on(wait);
    EXPECT_EQ(asked.waitWithTv((60 * SECOND) - 1), std::string());
    EXPECT_EQ(asked.wait(1), std::string("ended:viewerFailed"));
}

void anAppThatComesTooLateIsStopped() {
    TEST("a receiver that comes up after all is stopped, so that none is left on the TV");
    for (const bool stopped : {true, false}) {
        Story story;
        story.to(Place::Launching);
        if (stopped) EXPECT_EQ(story.on(StopAsked{}), std::string());
        if (!stopped) EXPECT_EQ(story.waitWithTv(30 * SECOND), std::string("ended:viewerFailed"));
        EXPECT_EQ(story.on(nothingRuns()), std::string());
        EXPECT_EQ(story.on(dishRuns()), std::string("tv:STOP"));
        EXPECT_EQ(story.on(nothingRuns()), std::string("tv:CLOSE close"));
    }
    Story never;
    never.to(Place::Launching);
    never.on(StopAsked{});
    EXPECT_EQ(never.waitWithTv(10 * SECOND), std::string("tv:CLOSE close"));
    Story fails; // and then there is nothing to wait for
    fails.to(Place::Launching);
    fails.on(StopAsked{});
    EXPECT_EQ(fails.on(fromTv(PLATFORM_NAMESPACE, R"({"type":"LAUNCH_ERROR"})")),
              std::string("tv:CLOSE close"));
}

void aReceiverIsSpokenToOnceItListens() {
    TEST("a receiver is asked every second from when it listens, and given up after ten");
    Story story;
    story.to(Place::Launching);
    EXPECT_EQ(story.on(dishRuns("1", false)), std::string("web-1:CONNECT"));
    EXPECT_EQ(story.waitWithTv(2 * SECOND), std::string());
    EXPECT_EQ(story.on(dishRuns("1", true)), std::string("web-1:PING"));
    EXPECT_EQ(story.waitWithTv((3 * SECOND) - 1), std::string("web-1:PING web-1:PING"));
    EXPECT_EQ(story.on(status()), std::string("web-1:STREAM_START+sound"));

    Story deaf;
    deaf.to(Place::Joining);
    const std::string did = deaf.waitWithTv(10 * SECOND);
    const std::string last = "ended:viewerFailed web-1:STOP tv:STOP";
    EXPECT_TELLING(did.size() > last.size() && did.substr(did.size() - last.size()) == last, did);
}

void anOldReceiverIsRefused() {
    TEST("a receiver whose protocol is older than the first is not used");
    for (const char* const protocol : {"0", "null", "\"1\""}) {
        Story story;
        story.to(Place::Joining);
        EXPECT_EQ(story.on(status(NONE, NONE, protocol)),
                  std::string("ended:viewerFailed web-1:STOP tv:STOP"));
    }
    Story newer;
    newer.to(Place::Joining);
    EXPECT_EQ(newer.on(status(NONE, NONE, "7")), std::string("web-1:STREAM_START+sound"));
}

void aFailureOnTheTvIsNoReasonToWait() {
    TEST(
        "a receiver that shows an old failure is started at once, and that is not held against it");
    Story story;
    story.to(Place::Joining);
    const auto old = failure("s-1", "unsupported");
    EXPECT_EQ(story.on(status(NONE, old)), std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(story.on(status(NONE, old)), std::string());
    EXPECT_EQ(story.on(status(stream("s-3", "starting"))), std::string());
    EXPECT_EQ(story.on(story.offer("s-3")), std::string("offer:s-3+sound"));
}

// ---- The receiver closes ------------------------------------------------------------

void aReceiverThatClosesTooSoonIsLaunchedOnceMore() {
    TEST("a receiver that closes before its offer is launched again, once");
    for (const Place place : {Place::Joining, Place::Starting}) {
        for (const bool says : {true, false}) {
            Story story;
            story.to(place);
            const std::string did = story.on(says ? appCloses() : nothingRuns());
            EXPECT_TELLING(did == "tv:GET_STATUS", nameOf(place) << ": " << did);
            // The device may take a moment to say so: the app that closed is not joined.
            EXPECT_EQ(story.on(dishRuns("1")), std::string());
            EXPECT_EQ(story.on(nothingRuns()), std::string("tv:LAUNCH"));
            EXPECT_EQ(story.on(dishRuns("2")), std::string("web-2:CONNECT web-2:PING"));
            EXPECT_EQ(story.on(nothingRuns()), std::string("ended:viewerFailed tv:CLOSE close"));
        }
    }
}

void aPersonWhoAsksAgainGetsAnotherLaunch() {
    TEST("the one launch by itself is for one asking, and a person may ask again");
    Story story;
    story.to(Place::Starting);
    EXPECT_EQ(story.on(appCloses()), std::string("tv:GET_STATUS"));
    story.on(dishRuns("2"));
    story.on(fromApp(DISH_NAMESPACE, R"({"type":"STATUS","protocol":1})", "web-2"));
    EXPECT_EQ(story.on(fromApp(DISH_NAMESPACE,
                               R"({"type":"STATUS","protocol":1,"streamFailure":)" +
                                   failure("s-1", "unsupported") + "}",
                               "web-2")),
              std::string("ended:viewerFailed"));
    EXPECT_EQ(story.on(PlayAsked{true}), std::string("web-2:STREAM_START+sound"));
    EXPECT_EQ(story.on(nothingRuns()), std::string("tv:GET_STATUS"));
}

void aReceiverThatClosesOnThePictureEndsIt() {
    TEST("a receiver somebody closes at the TV ends the picture at once, as stopped");
    const char* const again = "tv:GET_STATUS";
    const char* const left = "drop ended:stopped tv:CLOSE close";
    const char* const over = "tv:CLOSE close";
    expectEverywhere("the app closes", appCloses(),
                     {"", "", "", "", again, again, left, left, over, over});
    expectEverywhere("no app runs any more", nothingRuns(),
                     {"", "", "tv:LAUNCH", "", again, again, left, left, over, over});
    expectEverywhere("only the TV's own screen is left", homeScreen(),
                     {"", "", "tv:LAUNCH", "", again, again, left, left, over, over});
    // Whoever started another app wants that one.
    const char* const taken = "ended:stopped tv:CLOSE close";
    expectEverywhere("another app took the TV", anotherAppRuns(),
                     {"", "", "tv:LAUNCH", "", taken, taken, left, left, over, over});
    expectEverywhere("the receiver was started anew", dishRuns("2"),
                     {"", "", "web-2:CONNECT web-2:PING", "web-2:CONNECT web-2:PING", again, again,
                      left, left, over, over});
}

// ---- Stopping -----------------------------------------------------------------------

void aStopLeavesTheTvAsItWas() {
    TEST("it is stopped with clean reasons: appExited, closed, stopped, without lingering");
    for (const auto& [reason, word] : std::vector<std::pair<StopReason, std::string>>{
             {StopReason::AppExited, "appExited"},
             {StopReason::Closed, "closed"},
             {StopReason::Stopped, "stopped"},
         }) {
        Story clean;
        clean.to(Place::Live);
        EXPECT_EQ(clean.on(OverlayAsked{StreamOverlayMode::Pinned}),
                  std::string("web-1:STREAM_OVERLAY=pinned"));
        EXPECT_EQ(clean.on(OverlayAsked{StreamOverlayMode::Off}),
                  std::string("web-1:STREAM_OVERLAY=off"));
        EXPECT_EQ(clean.on(StopAsked{false, reason}), "drop web-1:STOP+" + word + " tv:STOP");
    }

    TEST("a stop closes the receiver and the link, and reports nothing");
    const char* const stop = "web-1:STOP tv:STOP";
    const char* const drop = "drop web-1:STOP tv:STOP";
    expectEverywhere("stop", StopAsked{},
                     {"close", "close", "tv:CLOSE close", "", stop, stop, drop, drop, stop, ""});
    const char* const fail = "drop web-1:STOP+failed";
    expectEverywhere(
        "stop, because this PC failed", StopAsked{true},
        {"close", "close", "tv:CLOSE close", "", stop, "web-1:STOP+failed", fail, fail, "", ""});
}

void aStopDoesNotWaitForAnAnswer() {
    TEST("a stop is over when the receiver is gone, was gone, or does not say for two seconds");
    const auto gone =
        fromTv(PLATFORM_NAMESPACE, R"({"type":"INVALID_REQUEST","reason":"INVALID_SESSION_ID"})");
    for (const CastEvent& event : {appCloses(), nothingRuns(), homeScreen(), gone}) {
        Story story;
        story.to(Place::Stopping);
        EXPECT_EQ(story.on(status()), std::string()); // a last word means nothing
        EXPECT_EQ(story.on(dishRuns()), std::string());
        EXPECT_EQ(story.on(event), std::string("tv:CLOSE close"));
        EXPECT(story.session().idle());
    }
    Story silent;
    silent.to(Place::Stopping);
    EXPECT_EQ(silent.wait((2 * SECOND) - 1), std::string());
    EXPECT_EQ(silent.wait(1), std::string("web-1:CLOSE tv:CLOSE close"));
}

void aPictureAskedForWhileItStopsComesNext() {
    TEST("a picture asked for while the last one stops starts when that is over");
    Story story;
    story.to(Place::Stopping);
    EXPECT_EQ(story.on(PlayAsked{false}), std::string());
    EXPECT_EQ(story.on(nothingRuns()), std::string("tv:CLOSE close open"));
    EXPECT_EQ(story.on(LinkUp{}), std::string("challenge"));

    Story dropped;
    dropped.to(Place::Stopping);
    dropped.on(PlayAsked{false});
    EXPECT_EQ(dropped.on(LinkDown{}), std::string("close open"));

    Story twice;
    twice.to(Place::Stopping);
    twice.on(PlayAsked{false});
    twice.on(StopAsked{});
    EXPECT_EQ(twice.on(nothingRuns()), std::string("tv:CLOSE close"));
}

// ---- Failures -----------------------------------------------------------------------

struct FailureRow {
    const char* reason;
    int again; // times this PC starts by itself
    const char* ended;
};
constexpr FailureRow FAILURES[] = {
    {"unsupported", 0, "viewerFailed"},     {"start-failed", 0, "viewerFailed"},
    {"decoder-failed", 0, "viewerFailed"},  {"start-timeout", 1, "viewerFailed"},
    {"connection-failed", 1, "viewerLost"}, {"stall-timeout", 0, "viewerLost"},
    {"sender-failed", 0, "viewerFailed"},   {"sun-spots", 0, "viewerFailed"},
};

void eachFailureHasItsEnd() {
    TEST("each failure ends the picture with its reason, and at most one start follows by itself");
    for (const FailureRow& row : FAILURES) {
        Story story;
        story.to(Place::Live);
        int starts = 0;
        std::string did;
        for (int i = 1; i <= 5; i++) {
            const std::string name = "s-" + std::to_string(i);
            did = story.on(status(NONE, failure(name, row.reason)));
            if (did.find("STREAM_START") == std::string::npos) break;
            EXPECT_EQ(did, std::string("drop web-1:STREAM_START+sound"));
            starts++;
            const std::string next = "s-" + std::to_string(i + 1);
            EXPECT_EQ(story.on(story.offer(next)), "offer:" + next + "+sound");
            story.on(status(stream(next, "live")));
        }
        EXPECT_TELLING(starts == row.again, row.reason << ": " << starts << " more starts");
        EXPECT_TELLING(did == std::string("drop ended:") + row.ended, row.reason << ": " << did);
    }
}

void twoKindsOfFailureShareTheOneStart() {
    TEST("the one start by itself is for the whole picture, whatever failed");
    Story story;
    story.to(Place::Live);
    EXPECT_EQ(story.on(status(NONE, failure("s-1", "start-timeout"))),
              std::string("drop web-1:STREAM_START+sound"));
    // It failed before it came to an offer this time.
    EXPECT_EQ(story.on(status(NONE, failure("s-3", "connection-failed"))),
              std::string("ended:viewerLost"));
    // A person who asks again gets the picture, and it may once more start by itself.
    EXPECT_EQ(story.on(PlayAsked{true}), std::string("web-1:STREAM_START+sound"));
    story.on(story.offer("s-5"));
    EXPECT_EQ(story.on(status(NONE, failure("s-5", "start-timeout"))),
              std::string("drop web-1:STREAM_START+sound"));
    EXPECT_EQ(story.on(status(NONE, failure("s-7", "start-timeout"))),
              std::string("ended:viewerFailed"));
}

void aFailureStaysOnTheTvForAWhile() {
    TEST("after a failure the receiver stays for thirty seconds, and then the TV is left");
    Story story;
    story.to(Place::Lingering);
    EXPECT(story.session().standing() == CastStanding::Off);
    EXPECT_EQ(story.waitWithTv((30 * SECOND) - 1), std::string());
    EXPECT_EQ(story.wait(1), std::string("web-1:STOP tv:STOP"));
    EXPECT_EQ(story.on(nothingRuns()), std::string("tv:CLOSE close"));

    Story first; // the receiver counts by itself, and may be the first to go
    first.to(Place::Lingering);
    EXPECT_EQ(first.on(appCloses()), std::string("tv:CLOSE close"));
}

void aNewPictureReusesTheReceiverThatIsOpen() {
    TEST("a picture asked for while the failure is still shown takes its place at once");
    Story story;
    story.to(Place::Lingering);
    story.waitWithTv(29 * SECOND);
    EXPECT_EQ(story.on(PlayAsked{true}), std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(story.waitWithTv(5 * SECOND), std::string());
    // And if the receiver closed on it, it is launched again.
    EXPECT_EQ(story.on(nothingRuns()), std::string("tv:GET_STATUS"));
}

void aReceiverThatNeverSaysAnythingIsGivenUp() {
    TEST("a start that brings neither an offer nor a failure is given up after fifteen seconds");
    for (const Place place : {Place::Starting, Place::Offered}) {
        Story story;
        story.to(place);
        EXPECT_EQ(story.waitWithTv((15 * SECOND) - 1), std::string());
        const std::string did = story.wait(1);
        const std::string drop = place == Place::Offered ? "drop " : "";
        EXPECT_EQ(did, "ended:viewerFailed " + drop + "web-1:STOP tv:STOP");
    }
}

void aStreamThatIsGoneIsLost() {
    TEST("a stream the receiver no longer knows is lost, and one that took its place left alone");
    Story gone;
    gone.to(Place::Live);
    EXPECT_EQ(gone.on(status()), std::string("ended:viewerLost drop web-1:STOP tv:STOP"));
    Story replaced;
    replaced.to(Place::Live);
    EXPECT_EQ(replaced.on(status(stream("s-9", "live"))),
              std::string("ended:viewerLost drop web-1:CLOSE tv:CLOSE close"));
}

struct TroubleRow {
    const char* what;
    Place at;
    CastEvent event;
    TimeMs then; // is waited out, if it is not zero
    CastTrouble trouble;
};

void everyEndSaysWhatWentWrong() {
    TEST("every end of a picture says what went wrong, for the log and the PC's own pages");
    const auto refused =
        fromTv(PLATFORM_NAMESPACE, R"({"type":"LAUNCH_ERROR","extendedError":"USER_NOT_ALLOWED"})");
    const auto pong = fromTv(HEARTBEAT_NAMESPACE, std::string(PONG));
    const TroubleRow rows[] = {
        {"no way there", Place::Connecting, LinkDown{}, 0, CastTrouble::Unreachable},
        {"no answer there", Place::Connecting, TimePassed{}, 10 * SECOND, CastTrouble::Unreachable},
        {"the link drops", Place::Live, LinkDown{}, 0, CastTrouble::LinkLost},
        {"no Cast device", Place::Proving, ProofJudged{AuthFault::Signature}, 0,
         CastTrouble::NotProven},
        {"no proof", Place::Proving, pong, 10 * SECOND, CastTrouble::NotProven},
        {"refused at the TV", Place::Launching, refused, 0, CastTrouble::LaunchRefused},
        {"it does not start", Place::Launching, pong, 30 * SECOND, CastTrouble::LaunchFailed},
        {"it does not speak", Place::Joining, pong, 10 * SECOND, CastTrouble::ReceiverSilent},
        {"it speaks an older protocol", Place::Joining, status(NONE, NONE, "0"), 0,
         CastTrouble::ReceiverTooOld},
        {"no offer", Place::Starting, pong, 15 * SECOND, CastTrouble::ReceiverSilent},
        {"another app", Place::Starting, anotherAppRuns(), 0, CastTrouble::LeftAtTv},
        {"closed at the TV", Place::Live, appCloses(), 0, CastTrouble::LeftAtTv},
        {"the stream is gone", Place::Live, status(), 0, CastTrouble::StreamFailed},
        {"the stream fails", Place::Live, status(NONE, failure("s-1", "decoder-failed")), 0,
         CastTrouble::StreamFailed},
    };
    for (const TroubleRow& row : rows) {
        Story story;
        story.to(row.at);
        std::string did = story.on(row.event);
        if (row.then > 0) did += story.waitWithTv(row.then);
        EXPECT_TELLING(did.find("ended:") != std::string::npos, row.what << ": " << did);
        EXPECT_TELLING(story.trouble() == row.trouble,
                       row.what << ": " << static_cast<int>(story.trouble()));
    }
    Story silent;
    silent.to(Place::Live);
    silent.wait(10 * SECOND);
    EXPECT(silent.trouble() == CastTrouble::LinkLost);
    Story closes;
    closes.to(Place::Joining);
    closes.on(appCloses());
    closes.on(dishRuns("2"));
    closes.on(nothingRuns());
    EXPECT(closes.trouble() == CastTrouble::ReceiverClosed);
    Story inUse;
    inUse.to(Place::Starting);
    inUse.on(inUse.error("not-owner", inUse.startId()));
    inUse.waitWithTv(13 * SECOND);
    EXPECT(inUse.trouble() == CastTrouble::InUse);
}

// ---- Errors -------------------------------------------------------------------------

void everyErrorToAStartIsHandled() {
    TEST("every error a start can get ends the picture, and is left to be read where it is shown");
    const struct {
        const char* code;
        const char* did;
    } rows[] = {
        {"unsupported", "ended:viewerFailed"},
        {"start-failed", "ended:viewerFailed"},
        {"invalid-command", "ended:viewerFailed web-1:STOP tv:STOP"},
        {"inactive-session", "ended:viewerFailed web-1:STOP tv:STOP"},
        {"probe-busy", "ended:viewerFailed web-1:STOP tv:STOP"},
        {"probe-failed", "ended:viewerFailed web-1:STOP tv:STOP"},
        {"engine-error", "ended:viewerFailed web-1:STOP tv:STOP"},
        {"sun-spots", "ended:viewerFailed web-1:STOP tv:STOP"},
    };
    for (const auto& row : rows) {
        Story story;
        story.to(Place::Starting);
        const std::string did = story.on(story.error(row.code, story.startId()));
        EXPECT_TELLING(did == row.did, row.code << ": " << did);
    }
    // One that failed is told twice, by its status and by the error to its request.
    Story twice;
    twice.to(Place::Starting);
    EXPECT_EQ(twice.on(status(NONE, failure("s-1", "unsupported"))),
              std::string("ended:viewerFailed"));
    EXPECT_EQ(twice.on(twice.error("unsupported", twice.startId())), std::string());
}

void anErrorToAnAnswerEndsThePicture() {
    TEST("an answer the receiver cannot use ends the picture, and other errors change nothing");
    Story story;
    story.to(Place::Offered);
    story.on(StreamAnswered{"s-1", "v=0"});
    EXPECT_EQ(story.on(story.error("engine-error", "77")), std::string());
    EXPECT_EQ(story.on(fromApp(DISH_NAMESPACE, R"({"type":"ERROR","code":"engine-error"})")),
              std::string());
    EXPECT_EQ(story.on(story.error("inactive-session", story.answerId())), std::string());
    story.on(StreamAnswered{"s-1", "v=0"});
    const CastEvent refused = story.error("engine-error", story.answerId());
    EXPECT_EQ(story.on(refused), std::string("ended:viewerFailed drop web-1:STOP+failed"));

    Story anew; // what it says to an old answer is not about the new stream
    anew.to(Place::Offered);
    anew.on(StreamAnswered{"s-1", "v=0"});
    const CastEvent late = anew.error("engine-error", anew.answerId());
    EXPECT_EQ(anew.on(StreamBroken{"s-1"}), std::string("drop web-1:STREAM_START+sound"));
    EXPECT_EQ(anew.on(late), std::string());
}

void anotherSendersPictureIsLeftAlone() {
    TEST("another sender's picture is waited for while it starts, and left alone while it shows");
    Story shows;
    shows.to(Place::Joining);
    EXPECT_EQ(shows.on(status(stream("s-4", "live"))), std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(shows.on(shows.error("not-owner", shows.startId())),
              std::string("ended:viewerFailed web-1:CLOSE tv:CLOSE close"));

    Story starts;
    starts.to(Place::Joining);
    starts.on(status(stream("s-4", "starting")));
    EXPECT_EQ(starts.on(starts.error("not-owner", starts.startId())), std::string());
    EXPECT_EQ(starts.waitWithTv(5 * SECOND), std::string());
    EXPECT_EQ(starts.on(status(NONE, failure("s-4", "start-timeout"))),
              std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(starts.on(starts.offer("s-6")), std::string("offer:s-6+sound"));

    Story comesUp;
    comesUp.to(Place::Starting);
    comesUp.on(comesUp.error("not-owner", comesUp.startId()));
    EXPECT_EQ(comesUp.on(status(stream("s-4", "live"))),
              std::string("ended:viewerFailed web-1:CLOSE tv:CLOSE close"));

    Story tooLong;
    tooLong.to(Place::Starting);
    tooLong.on(tooLong.error("not-owner", tooLong.startId()));
    EXPECT_EQ(tooLong.waitWithTv(13 * SECOND),
              std::string("ended:viewerFailed web-1:CLOSE tv:CLOSE close"));

    Story stopped; // and a stop does not close what another sender shows
    stopped.to(Place::Starting);
    stopped.on(stopped.error("not-owner", stopped.startId()));
    EXPECT_EQ(stopped.on(StopAsked{}), std::string("web-1:CLOSE tv:CLOSE close"));

    Story failed; // nor does a failure of this PC
    failed.to(Place::Starting);
    failed.on(failed.error("not-owner", failed.startId()));
    EXPECT_EQ(failed.on(StopAsked{true}), std::string("web-1:CLOSE tv:CLOSE close"));

    Story later; // nor does the end of the thirty seconds
    later.to(Place::Lingering);
    later.on(status(stream("s-8", "starting")));
    EXPECT_EQ(later.waitWithTv(30 * SECOND), std::string("web-1:CLOSE tv:CLOSE close"));
}

void aTvThatIsFreeAgainIsUsed() {
    TEST("once the other sender's picture is over, the receiver is this PC's to start and to stop");
    Story story;
    story.to(Place::Starting);
    story.on(story.error("not-owner", story.startId()));
    EXPECT_EQ(story.on(status(stream("s-4", "starting"))), std::string());
    const auto over = status(NONE, failure("s-4", "start-timeout"));
    EXPECT_EQ(story.on(over), std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(story.on(over), std::string()); // it is not this start that failed
    EXPECT_EQ(story.on(story.offer("s-6")), std::string("offer:s-6+sound"));
    EXPECT_EQ(story.on(StopAsked{}), std::string("drop web-1:STOP tv:STOP"));

    Story joined; // the same when the receiver simply gave this PC the TV
    joined.to(Place::Joining);
    joined.on(status(stream("s-4", "live")));
    EXPECT_EQ(joined.on(joined.offer("s-6")), std::string("offer:s-6+sound"));
    EXPECT_EQ(joined.on(StopAsked{}), std::string("drop web-1:STOP tv:STOP"));

    Story later;
    later.to(Place::Lingering);
    later.on(status(stream("s-8", "starting")));
    later.on(status());
    EXPECT_EQ(later.on(StopAsked{}), std::string("web-1:STOP tv:STOP"));

    Story closed; // and when the receiver that the other sender used has closed
    closed.to(Place::Joining);
    closed.on(status(stream("s-4", "live")));
    closed.on(appCloses());
    closed.on(dishRuns("2"));
    EXPECT_EQ(closed.on(StopAsked{}), std::string("web-2:STOP tv:STOP"));
}

// ---- The stream's own way -----------------------------------------------------------

void aStreamThatCannotReachTheTvIsTriedOnceMore() {
    TEST("a stream that finds no way is started once more, and then the TV is told");
    Story story;
    story.to(Place::Offered);
    EXPECT_EQ(story.on(StreamBroken{"s-9"}), std::string());
    EXPECT_EQ(story.on(StreamBroken{"s-1"}), std::string("drop web-1:STREAM_START+sound"));
    EXPECT_EQ(story.on(status(NONE, failure("s-1", "connection-failed"))), std::string());
    story.on(story.offer("s-2"));
    EXPECT_EQ(story.on(StreamBroken{"s-2"}),
              std::string("drop ended:viewerLost web-1:STOP+failed"));
}

void wordsOfAnotherStreamAreNotPassedOn() {
    TEST("an offer, an answer or a candidate of another stream goes nowhere");
    Story story;
    story.to(Place::Starting);
    const auto stale = fromApp(DISH_NAMESPACE, R"({"type":"STREAM_OFFER","sdp":"v=0",)"
                                               R"("sessionId":"s-1","requestId":"999"})");
    EXPECT_EQ(story.on(stale), std::string());
    EXPECT_EQ(story.on(StreamAnswered{"", "v=0"}), std::string());
    story.on(story.offer("s-1"));
    EXPECT_EQ(story.on(story.offer("s-1")), std::string());
    EXPECT_EQ(story.on(StreamAnswered{"s-0", "v=0"}), std::string());
    EXPECT_EQ(story.on(CandidateFound{"s-0", {}}), std::string());
    EXPECT_EQ(story.on(fromApp(DISH_NAMESPACE,
                               R"({"type":"STREAM_ICE","sessionId":"s-0","candidate":"c"})")),
              std::string());
}

void soundThatComesLaterNeedsANewStream() {
    TEST("sound turned on needs a stream that carries it, and sound turned off does not");
    Story with(true);
    with.to(Place::Live);
    EXPECT_EQ(with.on(SoundAsked{false}), std::string("sound:off"));
    EXPECT_EQ(with.on(SoundAsked{true}), std::string("sound:on"));
    Story without(false);
    without.to(Place::Live);
    EXPECT_EQ(without.on(SoundAsked{false}), std::string("sound:off"));
    EXPECT_EQ(without.on(SoundAsked{true}), std::string("drop web-1:STREAM_START+sound"));
    Story early(false);
    early.to(Place::Joining);
    EXPECT_EQ(early.on(SoundAsked{true}), std::string());
    EXPECT_EQ(early.on(status()), std::string("web-1:STREAM_START+sound"));
}

void soundMayChangeBeforeTheOffer() {
    TEST("sound that changes before the offer is there is not forgotten");
    Story on(false);
    on.to(Place::Starting);
    EXPECT_EQ(on.on(SoundAsked{true}), std::string("web-1:STREAM_START+sound"));
    EXPECT_EQ(on.on(on.offer("s-2")), std::string("offer:s-2+sound"));
    Story off(true);
    off.to(Place::Starting);
    EXPECT_EQ(off.on(SoundAsked{false}), std::string());
    EXPECT_EQ(off.on(off.offer("s-1")), std::string("offer:s-1"));

    Story waits(false); // for another sender's stream to end
    waits.to(Place::Starting);
    waits.on(waits.error("not-owner", waits.startId()));
    EXPECT_EQ(waits.on(SoundAsked{true}), std::string());
    EXPECT_EQ(waits.on(status()), std::string("web-1:STREAM_START+sound"));
}

// The whole way once, and what is done about each step.
std::string theWholeWay(Story& story) {
    std::string out;
    const auto step = [&](const CastEvent& event) { out += "[" + story.on(event) + "]"; };
    for (const CastEvent& event :
         {CastEvent(PlayAsked{true}), CastEvent(LinkUp{}), CastEvent(ProofJudged{}), nothingRuns(),
          dishRuns(), status(NONE, failure("s-0", "unsupported"))}) {
        step(event);
    }
    step(story.offer("s-1"));
    step(status(stream("s-1", "live")));
    step(status(NONE, failure("s-1", "start-timeout")));
    step(story.offer("s-3"));
    step(status(stream("s-3", "live")));
    step(StopAsked{});
    step(nothingRuns());
    return out;
}

void aSecondPictureKnowsNothingOfTheFirst() {
    TEST("wherever one picture ended, the next goes its whole way as if it were the first");
    Story fresh;
    const std::string expected = theWholeWay(fresh);
    const std::pair<const char*, CastEvent> before[] = {
        {"nothing", LinkDown{}},
        {"another sender's picture", status(stream("s-4", "live"))},
        {"the receiver's end", appCloses()},
    };
    for (const auto& [place, name] : PLACES) {
        for (const auto& [what, event] : before) {
            Story story;
            story.to(place);
            story.on(event);
            story.on(LinkDown{});
            const std::string did = theWholeWay(story);
            EXPECT_TELLING(did == expected, "after " << name << " and " << what << ": " << did);
        }
    }
}

void aStopOfASecondPictureKnowsNothingOfTheFirst() {
    TEST("a stop does the same for a second picture as for the first, wherever it stands");
    for (const auto& [place, name] : PLACES) {
        Story fresh;
        const std::string expected = fresh.to(place).on(StopAsked{});
        Story story;
        story.to(Place::Joining);
        story.on(status(stream("s-4", "live")));
        story.on(LinkDown{});
        const std::string did = story.to(place).on(StopAsked{});
        EXPECT_TELLING(did == expected, name << ": " << did);
    }
}

void aNewPictureTakesThePlaceOfTheOneThatPlays() {
    TEST("a picture asked for while one plays takes its place");
    const char* const again = "drop web-1:STREAM_START";
    expectEverywhere(
        "play", PlayAsked{false},
        {"", "", "", "", "", "web-1:STREAM_START", again, again, "web-1:STREAM_START", ""});
}

// ---- Strangers ----------------------------------------------------------------------

void strangersAreNotHeard() {
    TEST("what comes from elsewhere, or is no message of the protocol, changes nothing");
    Story story;
    story.to(Place::Live);
    const auto failed =
        R"({"type":"STATUS","protocol":1,"streamFailure":)" + failure("s-1", "unsupported") + "}";
    for (const CastEvent& event :
         {fromApp(DISH_NAMESPACE, failed, "web-2"), fromApp(CONNECTION_NAMESPACE, "{}"),
          fromApp(CONNECTION_NAMESPACE, std::string(CLOSE), "web-2"),
          fromApp("urn:x-cast:com.example", failed), fromApp(DISH_NAMESPACE, "{"),
          fromTv(DISH_NAMESPACE, failed), fromApp(PLATFORM_NAMESPACE, "{}"),
          fromTv(PLATFORM_NAMESPACE, "[]"), fromTv(CONNECTION_NAMESPACE, "")}) {
        EXPECT_EQ(story.on(event), std::string());
    }
    const auto bytes =
        Heard{{std::string(PLATFORM), "sender-7", std::string(PLATFORM_NAMESPACE), Bytes{1}}};
    EXPECT_EQ(story.on(bytes), std::string());
}

void whatIsIdleStaysIdle() {
    TEST("with nothing asked for, nothing happens and nothing is waited for");
    Story story;
    for (const CastEvent& event :
         {CastEvent(LinkUp{}), CastEvent(LinkDown{}), dishRuns(), status(),
          CastEvent(ProofJudged{}), CastEvent(StopAsked{}), CastEvent(StopAsked{true}),
          CastEvent(SoundAsked{true}), CastEvent(TimePassed{})}) {
        EXPECT_EQ(story.on(event), std::string());
        EXPECT(story.session().idle() && story.session().wakeAt() == NEVER);
    }
}

// ---- Whatever happens ---------------------------------------------------------------

// What holds of everything this PC does, in whatever order things happen.
class Rules {
  public:
    void follow(const CastEvent& event, const std::vector<CastEffect>& did,
                const CastSession& session) {
        if (std::holds_alternative<PlayAsked>(event)) wanted_ = true;
        if (std::holds_alternative<StopAsked>(event)) wanted_ = false;
        if (std::holds_alternative<LinkUp>(event)) up_ = true;
        if (const auto* const judged = std::get_if<ProofJudged>(&event)) {
            judging_ = false;
            proven_ = judged->fault == AuthFault::None;
        }
        for (const CastEffect& effect : did) {
            std::visit([this](const auto& what) { check(what); }, effect);
        }
        rule(session.idle() == !open_, "it is idle exactly while no link is open");
        rule(session.idle() == (session.wakeAt() == NEVER), "it has a time to wake unless idle");
        rule(wanted_ || session.standing() == CastStanding::Off, "nothing plays unasked");
        rule(!wanted_ || !session.idle(), "a picture that is wanted does not end without a word");
    }

    bool isOpen() const { return open_; }
    bool isUp() const { return up_; }
    bool isJudging() const { return judging_; }
    const std::string& broken() const { return broken_; }

  private:
    void rule(bool holds, const char* what) {
        if (!holds && broken_.empty()) broken_ = what;
    }

    void check(const OpenLink&) {
        rule(!open_, "one link at a time");
        open_ = true;
        up_ = proven_ = judging_ = false;
    }
    void check(const CloseLink&) {
        rule(open_ && !stream_, "a link is closed once, and its stream was dropped before");
        open_ = up_ = false;
    }
    void check(const ChallengeDevice&) { rule(up_ && !proven_, "each link is challenged once"); }
    void check(const JudgeProof&) {
        rule(up_ && !proven_ && !judging_, "each link's proof is judged once");
        judging_ = true;
    }
    void check(const Say& say) {
        const bool pong = *say.message.text() == std::string(PONG);
        rule(up_ && (proven_ || pong), "a device that has proven nothing is told nothing");
    }
    void check(const TakeOffer&) {
        rule(!stream_, "one stream at a time");
        stream_ = true;
    }
    void check(const DropStream&) {
        rule(stream_, "a stream is dropped once");
        stream_ = false;
    }
    void check(const TakeCandidate&) { rule(stream_, "a candidate is for a stream"); }
    void check(const SetStreamSound&) { rule(stream_, "a sound is set for a stream"); }
    void check(const ReportEnd&) {
        rule(wanted_, "an end is reported once, and only of a picture that is wanted");
        wanted_ = false;
    }

    bool open_ = false;
    bool up_ = false;
    bool judging_ = false;
    bool proven_ = false;
    bool stream_ = false;
    bool wanted_ = false;
    std::string broken_;
};

// A course of things drawn by lot. The device does what it is asked more often than not, or
// nothing would get far.
class Walk {
  public:
    explicit Walk(uint32_t seed) : random_(seed) {}

    void go() {
        constexpr int STEPS = 80;
        for (int i = 0; i < STEPS && rules_.broken().empty(); i++) step();
    }
    void stop() { on("stop", StopAsked{}); }
    // The device says nothing more, or no more than that it is there. Whether all is over
    // within that time, or a picture shows.
    enum class Device : uint8_t { Silent, OnlyThere };
    bool isOverWithin(TimeMs time, Device device = Device::Silent) {
        const TimeMs end = now_ + time;
        while (session_.wakeAt() <= end) {
            now_ = std::max(now_, session_.wakeAt());
            on("time", TimePassed{});
            if (session_.wakeAt() <= now_) return false; // it would wake on for ever
            if (device == Device::OnlyThere && rules_.isUp()) {
                on("pong", fromTv(HEARTBEAT_NAMESPACE, std::string(PONG)));
            }
        }
        const bool shows = session_.standing() == CastStanding::Showing ||
                           session_.standing() == CastStanding::Stalled;
        return (session_.idle() || shows) && isSound();
    }
    // Everything that happened, with what was done about it, for one that fails.
    std::string story() const { return rules_.broken() + '\n' + story_; }
    bool isSound() const { return rules_.broken().empty(); }

  private:
    uint32_t draw(uint32_t below) { return random_() % below; }
    bool rarely() { return draw(8) == 0; }
    bool sometimes() { return draw(3) == 0; }

    void on(const std::string& what, const CastEvent& event) {
        const auto did = session_.on(event, now_);
        story_ += what + ':';
        for (const CastEffect& effect : did) {
            story_ += ' ' + std::visit(Words{}, effect);
            note(effect);
        }
        story_ += '\n';
        rules_.follow(event, did, session_);
    }
    void note(const CastEffect& effect) {
        if (std::holds_alternative<OpenLink>(effect)) asked_.clear();
        if (std::holds_alternative<DropStream>(effect)) stream_.clear();
        if (const auto* const taken = std::get_if<TakeOffer>(&effect)) {
            stream_ = taken->offer.stream;
            asked_ = "a picture";
        }
        const auto* const say = std::get_if<Say>(&effect);
        if (say == nullptr || say->message.nameSpace == HEARTBEAT_NAMESPACE) return;
        const Json body = Json::parse(*say->message.text(), nullptr, false);
        asked_ = jsonStr(body, "type");
        if (asked_ == "STREAM_START") startId_ = jsonStr(body, "requestId");
        if (asked_ == "STREAM_ANSWER") answerId_ = jsonStr(body, "requestId");
    }

    void step() {
        now_ += rarely() ? draw(6 * SECOND) : draw(50);
        if (session_.wakeAt() <= now_) on("time", TimePassed{});
        if (rules_.isJudging()) {
            on("judged", ProofJudged{rarely() ? AuthFault::Revoked : AuthFault::None});
        } else if (!rules_.isOpen() || rarely()) {
            somebodyAsks();
        } else if (!rules_.isUp()) {
            on("link", rarely() ? CastEvent(LinkDown{}) : CastEvent(LinkUp{}));
        } else if (sometimes()) {
            anythingComes();
        } else {
            theDeviceAnswers();
        }
    }

    void somebodyAsks() {
        const CastEvent asked[] = {
            PlayAsked{sometimes()},           PlayAsked{sometimes()}, SoundAsked{sometimes()},
            StreamAnswered{someStream(), ""}, StopAsked{sometimes()}, StreamBroken{someStream()},
        };
        on("asked", asked[draw(std::size(asked))]);
    }

    void theDeviceAnswers() {
        if (asked_.empty()) {
            on("proof", proof());
        } else if (asked_ == "GET_STATUS" || asked_ == "LAUNCH") {
            on("runs", sometimes() ? nothingRuns() : dishRuns(someApp()));
        } else if (asked_ == "STREAM_START") {
            on("offer", offer());
        } else if (asked_ == "STOP") {
            on("runs", nothingRuns());
        } else {
            on("says", says());
        }
    }

    void anythingComes() {
        const CastEvent any[] = {
            proof(),
            dishRuns(app_, sometimes()),
            nothingRuns(),
            anotherAppRuns(),
            fromTv(PLATFORM_NAMESPACE, R"({"type":"LAUNCH_ERROR"})"),
            fromTv(PLATFORM_NAMESPACE, R"({"type":"INVALID_REQUEST"})"),
            fromTv(HEARTBEAT_NAMESPACE, std::string(PING)),
            appCloses(),
            offer(),
            refuses(startId_),
            refuses(answerId_),
            says(),
            says(),
            LinkDown{},
        };
        on("comes", any[draw(std::size(any))]);
    }

    std::string someApp() { return rarely() ? app_ = std::to_string(1 + draw(3)) : app_; }
    std::string someStream() {
        return stream_.empty() || rarely() ? "s-" + std::to_string(1 + draw(3)) : stream_;
    }
    static CastEvent proof() {
        return Heard{{std::string(PLATFORM), "sender-0", std::string(AUTH_NAMESPACE), Bytes{1}}};
    }
    CastEvent offer() {
        return fromApp(DISH_NAMESPACE,
                       R"({"type":"STREAM_OFFER","sdp":"v=0","sessionId":")" + someStream() +
                           R"(","requestId":")" + startId_ + R"("})",
                       "web-" + app_);
    }
    CastEvent refuses(const std::string& requestId) {
        constexpr const char* CODES[] = {"unsupported", "start-failed", "not-owner",
                                         "inactive-session", "engine-error"};
        return fromApp(DISH_NAMESPACE,
                       R"({"type":"ERROR","message":"","code":")" +
                           std::string(CODES[draw(std::size(CODES))]) + R"(","requestId":")" +
                           requestId + R"("})",
                       "web-" + app_);
    }
    CastEvent says() {
        constexpr const char* STAGES[] = {"starting", "live", "live", "stalled"};
        constexpr const char* FAULTS[] = {"start-timeout", "connection-failed", "decoder-failed"};
        const bool shows = stream_.empty() ? rarely() : !rarely();
        const std::string on =
            shows ? stream(someStream(), STAGES[draw(std::size(STAGES))]) : std::string(NONE);
        const std::string failed =
            rarely() ? failure(someStream(), FAULTS[draw(std::size(FAULTS))]) : std::string(NONE);
        CastEvent out = status(on, failed, rarely() ? "0" : "1");
        std::get<Heard>(out).message.source = "web-" + app_;
        return out;
    }

    std::minstd_rand random_;
    CastSession session_{"sender-7"};
    Rules rules_;
    TimeMs now_ = 100 * SECOND;
    // What the device knows: what it was asked last, and for what.
    std::string asked_;
    std::string startId_;
    std::string answerId_;
    std::string stream_;
    std::string app_ = "1";
    std::string story_;
};

// What went wrong on one walk, or from where it ended: there a device that falls silent is
// given up in time, one that does nothing a little later, and one that is stopped at once.
std::string wrongOnWalk(uint32_t seed) {
    const std::string which = "walk " + std::to_string(seed);
    Walk walk(seed);
    walk.go();
    if (!walk.isSound()) return which + ", " + walk.story();
    Walk silent = walk;
    if (!silent.isOverWithin(25 * SECOND)) return which + ", then silent, " + silent.story();
    Walk useless = walk;
    if (!useless.isOverWithin(120 * SECOND, Walk::Device::OnlyThere)) {
        return which + ", then useless, " + useless.story();
    }
    walk.stop();
    const bool left = walk.isOverWithin(10 * SECOND, Walk::Device::OnlyThere);
    return left ? "" : which + ", then stopped, " + walk.story();
}

void receiverLeaveAndBoundedReconnect() {
    TEST("RECEIVER_LEAVE ends Cast session immediately with LeftAtTv");
    Story leave;
    leave.to(Place::Live);
    const std::string did =
        leave.on(fromApp(DISH_NAMESPACE, R"({"type":"RECEIVER_LEAVE","sessionId":"s-1"})"));
    EXPECT(did.find("drop") != std::string::npos);
    EXPECT(did.find("ended:") != std::string::npos);
    EXPECT(leave.trouble() == CastTrouble::LeftAtTv);
    EXPECT(leave.session().idle());

    TEST("bounded 3-retry reconnect uses 1s/2s/4s backoff before terminal LinkLost");
    CastSession sess("sender-retry", /*maxReconnectRetries=*/3U);
    TimeMs now = 100 * SECOND;
    auto driveToLive = [&]() {
        (void)sess.on(PlayAsked{true}, now);
        (void)sess.on(LinkUp{}, now);
        (void)sess.on(ProofJudged{}, now);
        (void)sess.on(dishRuns(), now);
        const auto startEffs = sess.on(status(), now);
        std::string reqId = "2";
        for (const auto& e : startEffs) {
            if (const auto* s = std::get_if<Say>(&e)) {
                if (s->message.nameSpace == DISH_NAMESPACE && s->message.text() != nullptr) {
                    const Json j = Json::parse(*s->message.text(), nullptr, false);
                    if (jsonStr(j, "type") == "STREAM_START") reqId = jsonStr(j, "requestId");
                }
            }
        }
        const std::string offerJson = R"({"type":"STREAM_OFFER","requestId":")" + reqId +
                                      R"(","sessionId":"s-r","sdp":"v=0"})";
        (void)sess.on(fromApp(DISH_NAMESPACE, offerJson), now);
        (void)sess.on(status(stream("s-r", "live")), now);
    };
    driveToLive();
    EXPECT(sess.standing() == CastStanding::Showing);

    // Retry 1: 1s backoff -> Stalled, NOT idle, no ReportEnd yet.
    auto effs = sess.on(LinkDown{}, now);
    EXPECT(!sess.idle());
    EXPECT(sess.standing() == CastStanding::Stalled);
    EXPECT_EQ(sess.wakeAt(), now + SECOND);
    for (const auto& e : effs) EXPECT(!std::holds_alternative<ReportEnd>(e));

    now += SECOND;
    effs = sess.on(TimePassed{}, now);
    EXPECT(std::any_of(effs.begin(), effs.end(),
                       [](const CastEffect& e) { return std::holds_alternative<OpenLink>(e); }));

    // Retry 2: 2s backoff.
    effs = sess.on(LinkDown{}, now);
    EXPECT(!sess.idle());
    EXPECT_EQ(sess.wakeAt(), now + 2 * SECOND);
    now += 2 * SECOND;
    (void)sess.on(TimePassed{}, now);

    // Retry 3: 4s backoff.
    effs = sess.on(LinkDown{}, now);
    EXPECT(!sess.idle());
    EXPECT_EQ(sess.wakeAt(), now + 4 * SECOND);
    now += 4 * SECOND;
    (void)sess.on(TimePassed{}, now);

    // 4th failure exhausts budget -> terminal ReportEnd (ViewerLost) + idle!
    effs = sess.on(LinkDown{}, now);
    EXPECT(sess.idle());
    EXPECT(std::any_of(effs.begin(), effs.end(), [](const CastEffect& e) {
        if (const auto* r = std::get_if<ReportEnd>(&e)) {
            return r->reason == satellite::screen::EndReason::ViewerLost;
        }
        return false;
    }));
}

void whateverHappensTheRulesHold() {
    TEST("in whatever order things happen, a link, a stream and an end keep to their rules");
    constexpr uint32_t WALKS = 2000;
    std::string wrong;
    for (uint32_t seed = 1; seed <= WALKS && wrong.empty(); seed++) wrong = wrongOnWalk(seed);
    EXPECT_EQ(wrong, std::string());
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_session", [] {
        aPictureStartsStepByStep();
        figuresAreAskedForWhileItPlays();
        nothingIsKeptOfAPictureThatIsOver();
        aStallIsShownAndForgiven();
        nothingIsSaidToADeviceThatIsNotProven();
        aDeviceThatDoesNotAnswerIsNotProven();
        aLinkThatGoesEndsThePicture();
        aDeviceThatCannotBeReachedIsLost();
        aSilentDeviceIsLost();
        aHeartbeatIsAnswered();
        aReceiverThatRunsIsNotLaunched();
        aLaunchCanEndInMoreWaysThanOne();
        anAppThatComesTooLateIsStopped();
        aReceiverIsSpokenToOnceItListens();
        anOldReceiverIsRefused();
        aFailureOnTheTvIsNoReasonToWait();
        aReceiverThatClosesTooSoonIsLaunchedOnceMore();
        aPersonWhoAsksAgainGetsAnotherLaunch();
        aReceiverThatClosesOnThePictureEndsIt();
        aStopLeavesTheTvAsItWas();
        aStopDoesNotWaitForAnAnswer();
        aPictureAskedForWhileItStopsComesNext();
        eachFailureHasItsEnd();
        twoKindsOfFailureShareTheOneStart();
        aFailureStaysOnTheTvForAWhile();
        aNewPictureReusesTheReceiverThatIsOpen();
        aReceiverThatNeverSaysAnythingIsGivenUp();
        aStreamThatIsGoneIsLost();
        everyEndSaysWhatWentWrong();
        everyErrorToAStartIsHandled();
        anErrorToAnAnswerEndsThePicture();
        anotherSendersPictureIsLeftAlone();
        aTvThatIsFreeAgainIsUsed();
        aStreamThatCannotReachTheTvIsTriedOnceMore();
        wordsOfAnotherStreamAreNotPassedOn();
        soundThatComesLaterNeedsANewStream();
        soundMayChangeBeforeTheOffer();
        aSecondPictureKnowsNothingOfTheFirst();
        aStopOfASecondPictureKnowsNothingOfTheFirst();
        aNewPictureTakesThePlaceOfTheOneThatPlays();
        strangersAreNotHeard();
        whatIsIdleStaysIdle();
        receiverLeaveAndBoundedReconnect();
        whateverHappensTheRulesHold();
    });
}
