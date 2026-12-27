// SPDX-License-Identifier: LGPL-3.0-or-later

#include "test_util.h"

#include "core/driver_install.h"
#include "core/json.h"

#include <string>

using namespace satellite;

static void test_outcome_names_and_parsing() {
    TEST("driverInstallOutcomeName and parseDriverInstallOutcome round-trip all outcomes");
    EXPECT_EQ(std::string(driverInstallOutcomeName(DriverInstallOutcome::Unknown)),
              std::string("unknown"));
    EXPECT_EQ(std::string(driverInstallOutcomeName(DriverInstallOutcome::Installed)),
              std::string("installed"));
    EXPECT_EQ(std::string(driverInstallOutcomeName(DriverInstallOutcome::Upgraded)),
              std::string("upgraded"));
    EXPECT_EQ(std::string(driverInstallOutcomeName(DriverInstallOutcome::AlreadyCurrent)),
              std::string("already_current"));
    EXPECT_EQ(std::string(driverInstallOutcomeName(DriverInstallOutcome::KeptNewer)),
              std::string("kept_newer"));

    EXPECT(parseDriverInstallOutcome("installed") == DriverInstallOutcome::Installed);
    EXPECT(parseDriverInstallOutcome("upgraded") == DriverInstallOutcome::Upgraded);
    EXPECT(parseDriverInstallOutcome("already_current") == DriverInstallOutcome::AlreadyCurrent);
    EXPECT(parseDriverInstallOutcome("kept_newer") == DriverInstallOutcome::KeptNewer);
    EXPECT(parseDriverInstallOutcome("unknown") == DriverInstallOutcome::Unknown);
    EXPECT(parseDriverInstallOutcome("unexpected") == DriverInstallOutcome::Unknown);
}

static void test_parseHelperInstallResultJson_outcomes() {
    TEST("parseHelperInstallResultJson parses all success outcomes and metadata");
    {
        DriverInstallResult r;
        const std::string raw = R"({
            "ok": true,
            "outcome": "upgraded",
            "previousVersion": "2.1.0.1716",
            "installedVersion": "2.4.3.2031",
            "bundledVersion": "2.4.3.2031",
            "installedBesideRunning": false,
            "restartRequired": false,
            "errorCode": "",
            "error": ""
        })";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.outcome == DriverInstallOutcome::Upgraded);
        EXPECT_EQ(r.code, std::string("UPGRADED"));
        EXPECT_EQ(r.previousVersion, std::string("2.1.0.1716"));
        EXPECT_EQ(r.driverVersion, std::string("2.4.3.2031"));
        EXPECT_EQ(r.bundledVersion, std::string("2.4.3.2031"));
        EXPECT(!r.installedBesideRunning);
        EXPECT(!r.restartPending);
        EXPECT(r.error.empty());
    }
    {
        DriverInstallResult r;
        const std::string raw =
            R"({"ok":true,"outcome":"installed","installedVersion":"2.4.3.2031","bundledVersion":"2.4.3.2031"})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.outcome == DriverInstallOutcome::Installed);
        EXPECT_EQ(r.code, std::string("INSTALLED"));
    }
    {
        DriverInstallResult r;
        const std::string raw =
            R"({"ok":true,"outcome":"already_current","installedVersion":"2.4.3.2031"})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.outcome == DriverInstallOutcome::AlreadyCurrent);
        EXPECT_EQ(r.code, std::string("ALREADY_CURRENT"));
    }
    {
        DriverInstallResult r;
        const std::string raw =
            R"({"ok":true,"outcome":"kept_newer","installedVersion":"2.5.0.1","bundledVersion":"2.4.3.2031"})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.outcome == DriverInstallOutcome::KeptNewer);
        EXPECT_EQ(r.code, std::string("KEPT_NEWER"));
    }
    {
        DriverInstallResult r;
        const std::string raw = R"({"ok":true,"outcome":"unknown"})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.outcome == DriverInstallOutcome::Unknown);
        EXPECT_EQ(r.code, std::string("OK"));
    }
    {
        DriverInstallResult r;
        const std::string raw =
            R"({"ok":true,"outcome":"upgraded","installedBesideRunning":true,"restartRequired":false})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.installedBesideRunning);
        EXPECT(!r.restartPending);
        EXPECT_EQ(r.code, std::string("BESIDE_RUNNING"));
    }
    {
        DriverInstallResult r;
        const std::string raw =
            R"({"ok":true,"outcome":"upgraded","installedBesideRunning":true,"restartRequired":true})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(r.ok);
        EXPECT(r.installedBesideRunning);
        EXPECT(r.restartPending);
        EXPECT_EQ(r.code, std::string("RESTART_REQUIRED"));
    }
}

static void test_parseHelperInstallResultJson_errors_and_malformed() {
    TEST("parseHelperInstallResultJson parses error codes and never throws on malformed JSON");
    for (const char* code :
         {"SIGNING_BLOCKED", "ELEVATION_REQUIRED", "VERSION_INCOMPATIBLE", "DEPLOY_FAILED"}) {
        DriverInstallResult r;
        const std::string raw =
            std::string(R"({"ok":false,"errorCode":")") + code + R"(","error":"detailed failure"})";
        EXPECT(parseHelperInstallResultJson(raw, r));
        EXPECT(!r.ok);
        EXPECT_EQ(r.code, std::string(code));
        EXPECT_EQ(r.error, std::string("detailed failure"));
    }
    {
        DriverInstallResult r;
        EXPECT(parseHelperInstallResultJson(R"({"ok":false,"error":"generic error"})", r));
        EXPECT(!r.ok);
        EXPECT_EQ(r.code, std::string("FAILED"));
        EXPECT_EQ(r.error, std::string("generic error"));
    }
    {
        DriverInstallResult r;
        r.ok = true;
        EXPECT(!parseHelperInstallResultJson("", r));
        EXPECT(!parseHelperInstallResultJson("{not json", r));
        EXPECT(!parseHelperInstallResultJson("[]", r));
        EXPECT(!parseHelperInstallResultJson("42", r));
        EXPECT(!parseHelperInstallResultJson("{}", r));
        EXPECT(!parseHelperInstallResultJson(R"({"ok":"yes"})", r));
        EXPECT(r.ok); // untouched on parse failure
    }
}

static void test_protocol_compatibility() {
    TEST("isHidMaestroProtocolCompatible flags 1.x as incompatible and 2.x/empty as compatible");
    EXPECT(!isHidMaestroProtocolCompatible("1.4.7.12"));
    EXPECT(!isHidMaestroProtocolCompatible("1.8.1.2248"));
    EXPECT(!isHidMaestroProtocolCompatible("1.9.2.0"));
    EXPECT(isHidMaestroProtocolCompatible("2.0.0.0"));
    EXPECT(isHidMaestroProtocolCompatible("2.1.0.1716"));
    EXPECT(isHidMaestroProtocolCompatible("2.4.3.2031"));
    EXPECT(isHidMaestroProtocolCompatible(""));
}

static void test_running_driver_behind_staged() {
    TEST("isRunningDriverBehindStaged compares 3-part running release against 4-part DriverStore "
         "version");
    EXPECT(isRunningDriverBehindStaged("2.1.0", "2.4.3.2031"));
    EXPECT(isRunningDriverBehindStaged("2.4.2", "2.4.3.2031"));
    EXPECT(!isRunningDriverBehindStaged("2.4.3", "2.4.3.2031"));
    EXPECT(!isRunningDriverBehindStaged("2.5.0", "2.4.3.2031"));
    EXPECT(!isRunningDriverBehindStaged("", "2.4.3.2031"));
    EXPECT(!isRunningDriverBehindStaged("2.1.0", ""));
    EXPECT(!isRunningDriverBehindStaged("", ""));
    EXPECT(!isRunningDriverBehindStaged("unknown", "2.4.3.2031"));
}

static void test_verify_driver_upgrade_result() {
    TEST("verifyDriverUpgradeResult rejects stale or absent drivers and accepts current/newer");
    EXPECT(!verifyDriverUpgradeResult("2.1.0.1716", "2.4.3.2031", true));
    EXPECT(!verifyDriverUpgradeResult("2.4.2.9999", "2.4.3.2031", true));
    EXPECT(verifyDriverUpgradeResult("2.4.3.2031", "2.4.3.2031", true));
    EXPECT(verifyDriverUpgradeResult("2.5.0.0", "2.4.3.2031", true));
    EXPECT(!verifyDriverUpgradeResult("2.4.3.2031", "2.4.3.2031", false));
    EXPECT(!verifyDriverUpgradeResult("", "2.4.3.2031", false));
    EXPECT(verifyDriverUpgradeResult("", "2.4.3.2031", true));
}

static void test_build_driver_install_response_json() {
    TEST("buildDriverInstallResponseJson produces backwards-compatible valid JSON");
    {
        DriverInstallResult r;
        r.ok = true;
        r.outcome = DriverInstallOutcome::Upgraded;
        r.code = "UPGRADED";
        r.previousVersion = "2.1.0.1716";
        r.driverVersion = "2.4.3.2031";
        r.bundledVersion = "2.4.3.2031";
        r.restartPending = false;
        r.installedBesideRunning = true;

        Json parsed;
        EXPECT(jsonParse(buildDriverInstallResponseJson(r), parsed));
        EXPECT_EQ(jsonBool(parsed, "ok"), true);
        EXPECT(!parsed.contains("error"));
        EXPECT_EQ(jsonStr(parsed, "code"), std::string("UPGRADED"));
        EXPECT_EQ(jsonStr(parsed, "outcome"), std::string("upgraded"));
        EXPECT_EQ(jsonStr(parsed, "previousVersion"), std::string("2.1.0.1716"));
        EXPECT_EQ(jsonStr(parsed, "driverVersion"), std::string("2.4.3.2031"));
        EXPECT_EQ(jsonStr(parsed, "bundledVersion"), std::string("2.4.3.2031"));
        EXPECT_EQ(jsonBool(parsed, "restartPending", true), false);
        EXPECT_EQ(jsonBool(parsed, "installedBesideRunning"), true);
    }
    {
        DriverInstallResult r;
        r.ok = false;
        r.code = "ELEVATION_DECLINED";
        r.error = "Elevation was declined";
        r.bundledVersion = "2.4.3.2031";

        Json parsed;
        EXPECT(jsonParse(buildDriverInstallResponseJson(r), parsed));
        EXPECT_EQ(jsonBool(parsed, "ok", true), false);
        EXPECT_EQ(jsonStr(parsed, "error"), std::string("Elevation was declined"));
        EXPECT_EQ(jsonStr(parsed, "code"), std::string("ELEVATION_DECLINED"));
        EXPECT_EQ(jsonStr(parsed, "outcome"), std::string("unknown"));
        EXPECT(parsed["previousVersion"].is_null());
        EXPECT(parsed["driverVersion"].is_null());
        EXPECT_EQ(jsonStr(parsed, "bundledVersion"), std::string("2.4.3.2031"));
    }
    {
        DriverInstallResult r;
        r.ok = false;

        Json parsed;
        EXPECT(jsonParse(buildDriverInstallResponseJson(r), parsed));
        EXPECT_EQ(jsonBool(parsed, "ok", true), false);
        EXPECT(!jsonStr(parsed, "error").empty());
        EXPECT_EQ(jsonStr(parsed, "code"), std::string("FAILED"));
    }
}

int main() {
    return satellite::test::runMain("driver_install", [] {
        test_outcome_names_and_parsing();
        test_parseHelperInstallResultJson_outcomes();
        test_parseHelperInstallResultJson_errors_and_malformed();
        test_protocol_compatibility();
        test_running_driver_behind_staged();
        test_verify_driver_upgrade_result();
        test_build_driver_install_response_json();
    });
}
