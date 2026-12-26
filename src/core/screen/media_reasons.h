// SPDX-License-Identifier: LGPL-3.0-or-later

// The one reason a line of the dashboard gives, of the screen or of the sound.
#pragma once

#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"

namespace satellite::screen {

// Satellite's own two, which no adapter gives. Both hold for the screen and the sound
// alike: the two go out through one port, and one thread makes every call into the system.
inline constexpr const char* PORT_IN_USE = "portInUse";
inline constexpr const char* NOT_RESPONDING = "notResponding";

struct LaneTrouble {
    bool portTaken = false;         // another program holds the screen port
    bool stoppedResponding = false; // a call into the system has not come back
};

// The first that holds, in the order of the design's table: what cannot be put right, then
// the two above, then what an adapter says is in the way. Empty when it is ready.
template <typename Reason>
constexpr const char* lineReason(Reason adapters, const LaneTrouble& trouble) noexcept {
    if (faultOf(adapters) == MediaFault::NotSupported) return reasonName(adapters);
    if (trouble.portTaken) return PORT_IN_USE;
    if (trouble.stoppedResponding) return NOT_RESPONDING;
    return reasonName(adapters);
}

} // namespace satellite::screen
