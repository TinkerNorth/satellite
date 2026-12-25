// SPDX-License-Identifier: LGPL-3.0-or-later

// The apps this PC can start and show.
#pragma once

#include "core/screen/app_table.h"

#include <functional>
#include <string>
#include <vector>

namespace satellite::screen {

// Control calls only, one thread at a time.
class IAppsPort {
  public:
    virtual ~IAppsPort() = default;
    // What is installed now, in the order to show it. At most MAX_APPS are shown;
    // the desktop is one of them whether it is listed here or not.
    virtual std::vector<FoundApp> list() = 0;
    // Returns once the start was asked for, not once the app is up.
    // The platform's number when it could not be started at all, and only that: what is
    // on a PC is not for a log file, and a platform's own words can name it.
    virtual std::optional<int64_t> start(const std::string& id) = 0;
    virtual void bringForward(const std::string& id) = 0;
    // Asks; never ends a process.
    virtual void askToClose(const std::string& id) = 0;
    // Runs on any thread whenever `list` would answer differently: an app was
    // found, started or exited. Set once, before the first call; it only signals.
    virtual void setChangeCallback(std::function<void()> changed) = 0;
};

} // namespace satellite::screen
