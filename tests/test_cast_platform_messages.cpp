// SPDX-License-Identifier: LGPL-3.0-or-later
// The words between this PC and a Cast device's platform. What the device says here is as
// it was recorded, cut down to what a test is about.
#include "core/cast/platform_messages.h"
#include "core/json.h"
#include "test_util.h"

#include <string>
#include <variant>

using namespace satellite::cast;
using satellite::Json;

namespace {

void whatIsSaidIsWhatADeviceReads() {
    TEST("each request is the object a device expects");
    const struct {
        std::string said;
        const char* expected;
    } rows[] = {
        {platformStatusRequest(1), R"({"type":"GET_STATUS","requestId":1})"},
        {launchRequest(4), R"({"type":"LAUNCH","requestId":4,"appId":"504F4E7F"})"},
        {stopAppRequest(12, "6578a978-7067"),
         R"({"type":"STOP","requestId":12,"sessionId":"6578a978-7067"})"},
    };
    for (const auto& row : rows) {
        EXPECT_TELLING(Json::parse(row.said, nullptr, false) == Json::parse(row.expected),
                       row.said);
    }
}

void aTypeIsReadOffAnObject() {
    TEST("a word is told by its type, and by nothing else");
    EXPECT(isOfType(std::string(PING), "PING"));
    EXPECT(isOfType(R"({"type":"CLOSE","reasonCode":5})", "CLOSE"));
    EXPECT(!isOfType(std::string(PING), "PONG"));
    for (const char* const text : {"", "PING", "[]", R"(["PING"])", R"({"type":["PING"]})",
                                   R"({"kind":"PING"})", R"({"type":"PING")"}) {
        EXPECT_TELLING(!isOfType(text, "PING"), text);
    }
}

std::string statusWith(const std::string& applications) {
    return R"({"requestId":0,"status":{)" + applications +
           R"("userEq":{},"volume":{"controlType":"attenuation","level":1,"muted":false,)"
           R"("stepInterval":0.05}},"type":"RECEIVER_STATUS"})";
}

const char* const DISH = R"({"appId":"504F4E7F","displayName":"Dish","isIdleScreen":false,)"
                         R"("launchedFromCloud":false,"namespaces":[{"name":)"
                         R"("urn:x-cast:com.tinkernorth.dish"}],"sessionId":"6578a978",)"
                         R"("statusText":"","transportId":"web-7","universalAppId":"504F4E7F"})";

void theAppThatRunsIsRead() {
    TEST("a status says whether the receiver runs, where, and whether it hears yet");
    const RunningApp dish{"6578a978", "web-7", true};
    const RunningApp deaf{"6578a978", "web-7", false};
    const std::string one(DISH);
    const std::string other = R"({"appId":"CC1AD845","sessionId":"a","transportId":"a"})";
    const std::string home = R"({"appId":"E8C28D3C","isIdleScreen":true,"sessionId":"h"})";
    const std::string early = R"({"appId":"504F4E7F","namespaces":[],"sessionId":"6578a978",)"
                              R"("transportId":"web-7"})";
    const std::string plain = R"({"appId":"504F4E7F","sessionId":"6578a978","transportId":"web-7",)"
                              R"("namespaces":["urn:x-cast:com.tinkernorth.dish",7]})";
    const struct {
        const char* what;
        std::string applications;
        std::optional<RunningApp> app;
        bool taken = false;
    } rows[] = {
        {"no list of apps", "", std::nullopt},
        {"an empty one", R"("applications":[],)", std::nullopt},
        {"the receiver", R"("applications":[)" + one + "],", dish},
        {"another app", R"("applications":[)" + other + "],", std::nullopt, true},
        {"the TV's own screen", R"("applications":[)" + home + "],", std::nullopt},
        {"the receiver after another", R"("applications":[)" + other + "," + one + "],", dish,
         true},
        {"a receiver that has just started", R"("applications":[)" + early + "],", deaf},
        {"namespaces that are no objects", R"("applications":[)" + plain + "],", deaf},
        {"a receiver with no session",
         R"("applications":[{"appId":"504F4E7F","transportId":"web-7"}],)", std::nullopt},
        {"a receiver with no transport",
         R"("applications":[{"appId":"504F4E7F","sessionId":"6578a978"}],)", std::nullopt},
        {"apps that are none", R"("applications":[1,"a",null],)", std::nullopt},
    };
    for (const auto& row : rows) {
        const PlatformSaid said = readPlatformSaid(statusWith(row.applications));
        const auto* const status = std::get_if<PlatformStatus>(&said);
        EXPECT_TELLING(status != nullptr && status->app == row.app && status->taken == row.taken,
                       row.what);
    }
}

void aLaunchHasMoreEndsThanOne() {
    TEST("a launch may wait for a person, be refused by that person, or fail");
    const auto isWait = [](const PlatformSaid& said) {
        return std::holds_alternative<LaunchWaits>(said);
    };
    EXPECT(isWait(readPlatformSaid(
        R"({"launchRequestId":4,"status":"USER_PENDING_AUTHORIZATION","type":"LAUNCH_STATUS"})")));
    EXPECT(!isWait(readPlatformSaid(
        R"({"launchRequestId":4,"status":"USER_ALLOWED","type":"LAUNCH_STATUS"})")));

    const struct {
        const char* text;
        bool refused;
    } rows[] = {
        {R"({"requestId":3,"reason":"NOT_FOUND","type":"LAUNCH_ERROR"})", false},
        {R"({"requestId":3,"type":"LAUNCH_ERROR"})", false},
        {R"({"extendedError":"USER_NOT_ALLOWED","reason":"CANCELLED","type":"LAUNCH_ERROR"})",
         true},
        {R"({"extendedError":"USER_NOTIFICATIONS_DISABLED","type":"LAUNCH_ERROR"})", false},
    };
    for (const auto& row : rows) {
        const PlatformSaid said = readPlatformSaid(row.text);
        const auto* const failed = std::get_if<LaunchFailed>(&said);
        EXPECT_TELLING(failed != nullptr && failed->refused == row.refused, row.text);
    }
}

void aRefusedRequestIsTold() {
    TEST("a request the device refuses is told, whatever its reason");
    EXPECT(std::holds_alternative<RequestRefused>(readPlatformSaid(
        R"({"requestId":2,"reason":"INVALID_SESSION_ID","type":"INVALID_REQUEST"})")));
}

void whatIsNothingSaysNothing() {
    TEST("what this PC does not act on, or cannot read, says nothing");
    for (const char* const text :
         {"", "{", "null", "[]", "{}", R"({"type":7})", R"({"type":"MULTIZONE_STATUS"})",
          R"({"type":"RECEIVER_STATUS"})", R"({"type":"RECEIVER_STATUS","status":[]})"}) {
        EXPECT_TELLING(std::holds_alternative<std::monostate>(readPlatformSaid(text)), text);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_platform_messages", [] {
        whatIsSaidIsWhatADeviceReads();
        aTypeIsReadOffAnObject();
        theAppThatRunsIsRead();
        aLaunchHasMoreEndsThanOne();
        aRefusedRequestIsTold();
        whatIsNothingSaysNothing();
    });
}
