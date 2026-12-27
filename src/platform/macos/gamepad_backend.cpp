// SPDX-License-Identifier: LGPL-3.0-or-later
// Entitled (production) builds publish virtual DualShock 4 pads through
// IOHIDUserDevice and report the `machid` backend. Unentitled processes (dev
// machines, CI runners) and SDKs without the header fall back to exactly the
// historical stub values: id `none`, unsupported, unavailable — the web UI
// hides the backend panel and controller descriptors apply as
// backendUnavailable, byte-identical to the pre-backend macOS build.
#include "core/gamepad_backend.h"

#include "mac_hid_gamepad_adapter.h"

BackendStatus probeBackend() {
    return macHidBackendStatus(MacHidGamepadAdapter::runtimeAvailable());
}

std::vector<satellite::BackendRuntimeStatus> enumerateBackends() {
    BackendStatus s = probeBackend();
    return {
        {s.id, s.available, (s.errorCode != nullptr) ? std::string(s.errorCode) : std::string()}};
}

void invalidateBackendStatusCache() {}

bool installBundledDriver(const std::string& /*backendId*/, std::string& outError) {
    outError = "This host ships no installable driver";
    return false;
}

satellite::DriverInstallResult installBundledDriverDetailed(const std::string& /*backendId*/) {
    satellite::DriverInstallResult r;
    r.ok = false;
    r.code = "UNSUPPORTED_BACKEND";
    r.error = "This host ships no installable driver";
    return r;
}

bool isDriverInstallInFlight() { return false; }
