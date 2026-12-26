// SPDX-License-Identifier: LGPL-3.0-or-later

// The door for the stand-in device a developer runs: a Cast device made of a browser on the
// same PC, with certificates of its own making. A release has no such door, whatever its
// environment says, and does not even look.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace satellite::cast {

struct CastDevelopment {
    bool onThisPc = false;    // the search looks on this PC too, where the stand-in runs
    bool nowhereElse = false; // and on no network: SATELLITE_CAST_SEARCH=loopback
    // One more authority for a device's proof (net/cast_device_auth.h), as PEM: what is in the
    // file SATELLITE_CAST_DEV_ROOT names.
    std::string extraRoot;
};

// `variable` reads the environment and `file` a whole file; either is empty when there is
// none.
CastDevelopment castDevelopment(std::string_view version,
                                const std::function<std::string(const char*)>& variable,
                                const std::function<std::string(const std::string&)>& file);
// With the environment and the files of this PC.
CastDevelopment castDevelopment(std::string_view version);

} // namespace satellite::cast
