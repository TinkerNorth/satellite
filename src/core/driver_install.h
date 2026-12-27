// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure driver-install result contract, helper JSON parser, protocol/version
// compatibility predicates, and REST response builder. Header-only and
// OS-free so every platform and pure test target compiles and verifies it.
#pragma once

#include "core/json.h"
#include "core/semver.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace satellite {

enum class DriverInstallOutcome : uint8_t {
    Unknown = 0,
    Installed = 1,
    Upgraded = 2,
    AlreadyCurrent = 3,
    KeptNewer = 4,
};

inline const char* driverInstallOutcomeName(DriverInstallOutcome outcome) {
    switch (outcome) {
    case DriverInstallOutcome::Installed:
        return "installed";
    case DriverInstallOutcome::Upgraded:
        return "upgraded";
    case DriverInstallOutcome::AlreadyCurrent:
        return "already_current";
    case DriverInstallOutcome::KeptNewer:
        return "kept_newer";
    case DriverInstallOutcome::Unknown:
        return "unknown";
    }
    return "unknown";
}

inline DriverInstallOutcome parseDriverInstallOutcome(std::string_view name) {
    if (name == "installed") return DriverInstallOutcome::Installed;
    if (name == "upgraded") return DriverInstallOutcome::Upgraded;
    if (name == "already_current") return DriverInstallOutcome::AlreadyCurrent;
    if (name == "kept_newer") return DriverInstallOutcome::KeptNewer;
    return DriverInstallOutcome::Unknown;
}

struct DriverInstallResult {
    bool ok = false;
    DriverInstallOutcome outcome = DriverInstallOutcome::Unknown;
    std::string code;
    std::string error;
    std::string previousVersion;
    std::string driverVersion;
    std::string bundledVersion;
    bool restartPending = false;
    bool installedBesideRunning = false;
};

inline const char* driverInstallSuccessCode(const DriverInstallResult& r) {
    if (r.restartPending) return "RESTART_REQUIRED";
    if (r.installedBesideRunning) return "BESIDE_RUNNING";
    switch (r.outcome) {
    case DriverInstallOutcome::Installed:
        return "INSTALLED";
    case DriverInstallOutcome::Upgraded:
        return "UPGRADED";
    case DriverInstallOutcome::AlreadyCurrent:
        return "ALREADY_CURRENT";
    case DriverInstallOutcome::KeptNewer:
        return "KEPT_NEWER";
    case DriverInstallOutcome::Unknown:
        return "OK";
    }
    return "OK";
}

// Parses the JSON file written by `satellite-hm-helper.exe install-driver --result-file`.
// Never throws. Returns false if the payload is malformed or missing the boolean `ok` field.
inline bool parseHelperInstallResultJson(std::string_view jsonText, DriverInstallResult& out) {
    if (jsonText.empty()) return false;
    Json j;
    if (!jsonParse(std::string(jsonText), j) || !j.is_object()) return false;
    const auto okIt = j.find("ok");
    if (okIt == j.end() || !okIt->is_boolean()) return false;

    DriverInstallResult parsed;
    parsed.ok = okIt->get<bool>();
    parsed.outcome = parseDriverInstallOutcome(jsonStr(j, "outcome"));
    parsed.previousVersion = jsonStr(j, "previousVersion");
    parsed.driverVersion = jsonStr(j, "installedVersion");
    if (parsed.driverVersion.empty()) parsed.driverVersion = jsonStr(j, "driverVersion");
    parsed.bundledVersion = jsonStr(j, "bundledVersion");
    parsed.installedBesideRunning = jsonBool(j, "installedBesideRunning", false);
    parsed.restartPending =
        jsonBool(j, "restartRequired", false) || jsonBool(j, "restartPending", false);
    parsed.error = jsonStr(j, "error");
    const std::string helperErrorCode = jsonStr(j, "errorCode");
    if (parsed.ok) {
        parsed.code = driverInstallSuccessCode(parsed);
    } else {
        parsed.code = !helperErrorCode.empty() ? helperErrorCode : std::string("FAILED");
    }

    out = std::move(parsed);
    return true;
}

// HIDMaestro 2.x speaks protocol 4; any installed 1.x driver cannot serve it
// and requires an upgrade before HIDMaestro controllers can work.
inline bool isHidMaestroProtocolCompatible(const std::string& driverVersion) {
    if (driverVersion.empty()) return true;
    return compareDottedVersion(driverVersion, "2.0.0") >= 0;
}

// Compares the 3-part major.minor.patch release of a running driver (as
// Global\HIDMaestroVersion<N> reports it, e.g. "2.1.0") against the staged
// DriverStore version (4-part, e.g. "2.4.3.2031"). Returns true only when the
// running release is strictly behind the staged major.minor.patch.
inline bool isRunningDriverBehindStaged(const std::string& runningVersion,
                                        const std::string& stagedVersion) {
    if (runningVersion.empty() || stagedVersion.empty()) return false;
    const std::vector<std::string> running = semverSplitDots(runningVersion);
    const std::vector<std::string> staged = semverSplitDots(stagedVersion);
    if (running.empty() || staged.empty()) return false;
    if (!semverIdentIsNumeric(running[0]) || !semverIdentIsNumeric(staged[0])) return false;

    for (size_t i = 0; i < 3; ++i) {
        const std::string rPart =
            (i < running.size() && semverIdentIsNumeric(running[i])) ? running[i] : "0";
        const std::string sPart =
            (i < staged.size() && semverIdentIsNumeric(staged[i])) ? staged[i] : "0";
        const int cmp = semverCompareNumericIdent(rPart, sPart);
        if (cmp != 0) return cmp < 0;
    }
    return false;
}

// Verifies that after a driver install/upgrade attempt, the driver is present
// and at least as new as the bundled version when both versions are known.
inline bool verifyDriverUpgradeResult(const std::string& installedVersion,
                                      const std::string& bundledVersion, bool driverInstalled) {
    if (!driverInstalled) return false;
    if (!installedVersion.empty() && !bundledVersion.empty() &&
        compareDottedVersion(installedVersion, bundledVersion) < 0) {
        return false;
    }
    return true;
}

// Backwards-compatible response for POST /api/backend/install-driver: preserves
// `ok` (and non-empty `error` on failure) while carrying additive structured
// outcome fields.
inline std::string buildDriverInstallResponseJson(const DriverInstallResult& r) {
    JsonOut j;
    j["ok"] = r.ok;
    if (!r.ok) { j["error"] = r.error.empty() ? std::string("Driver install failed") : r.error; }
    j["code"] = r.code.empty()
                    ? (r.ok ? std::string(driverInstallSuccessCode(r)) : std::string("FAILED"))
                    : r.code;
    j["outcome"] = driverInstallOutcomeName(r.outcome);
    if (r.previousVersion.empty()) {
        j["previousVersion"] = nullptr;
    } else {
        j["previousVersion"] = r.previousVersion;
    }
    if (r.driverVersion.empty()) {
        j["driverVersion"] = nullptr;
    } else {
        j["driverVersion"] = r.driverVersion;
    }
    if (r.bundledVersion.empty()) {
        j["bundledVersion"] = nullptr;
    } else {
        j["bundledVersion"] = r.bundledVersion;
    }
    j["restartPending"] = r.restartPending;
    j["installedBesideRunning"] = r.installedBesideRunning;
    return jsonDump(j);
}

} // namespace satellite
