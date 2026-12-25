// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast devices on the PC's network, and the PC as their sender.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/screen_director.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace satellite::screen {

struct CastDevice {
    CastRef ref = 0;    // never 0 and never reused for another device
    std::string target; // "cast:<id>", the same for a device each time it is found
    std::string name;
    std::string model;
    std::vector<uint32_t> addresses{}; // network order; for this program only
};

struct CastSearch {
    bool searching = false;
    std::vector<CastDevice> found;
};

// Control calls only, one thread at a time.
class ICastPort {
  public:
    virtual ~ICastPort() = default;
    // False: this build finds nothing, and never searches.
    virtual bool supported() const = 0;
    // Starts a search of a few seconds, or extends the one that runs.
    virtual CastSearch search() = 0;
    // What was found, with no new search.
    virtual CastSearch found() const = 0;
    virtual void start(CastRef device, bool sound) = 0;
    virtual void setSound(CastRef device, bool sound) = 0;
    virtual void stop(CastRef device, EndReason reason) = 0;
    // Runs on any thread when a device stopped showing the picture by itself, with
    // what its sender reads: `ViewerFailed` when it said it cannot play the picture or
    // did not prove that it is a Cast device (one that did not is sent nothing),
    // `ViewerLost` when the link or the stream to it dropped, `Stopped` when a person
    // at the TV left the receiver.
    using FailedCallback = std::function<void(CastRef device, EndReason reason)>;
    virtual void setFailedCallback(FailedCallback failed) = 0;
};

} // namespace satellite::screen
