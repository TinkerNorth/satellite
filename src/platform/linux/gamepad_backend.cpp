// SPDX-License-Identifier: LGPL-3.0-or-later
// "module not loaded" and "not built into the kernel" both surface as
// DEVICE_MISSING; the web UI's `modprobe uinput` copy covers both.
#include "core/gamepad_backend.h"

#include <sys/stat.h>
#include <unistd.h>

BackendStatus probeBackend() {
    BackendStatus status;
    status.id = BACKEND_ID_UINPUT;
    status.supported = true;

    struct stat st;
    if (::stat("/dev/uinput", &st) != 0) {
        status.available = false;
        status.errorCode = "DEVICE_MISSING";
        return status;
    }

    if (::access("/dev/uinput", W_OK) != 0) {
        status.available = false;
        status.errorCode = "PERMISSION_DENIED";
        return status;
    }

    status.available = true;
    status.errorCode = nullptr;
    return status;
}

std::vector<satellite::BackendRuntimeStatus> enumerateBackends() {
    BackendStatus s = probeBackend();
    return {{BACKEND_ID_UINPUT, s.available,
             (s.errorCode != nullptr) ? std::string(s.errorCode) : std::string()}};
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
