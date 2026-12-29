// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure least-privilege input governance, MS-SAT-5 close authorization, and
// panic-mute sub-domain for ScreenDomain.
#pragma once

#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"

#include <optional>
#include <vector>

namespace satellite::screen {

class InputGovernance {
  public:
    bool panicMutedGuests() const noexcept { return panicMutedGuests_; }

    StreamInputPolicy defaultInputPolicyFor(const HostCapabilitiesState& caps,
                                            DeviceRole role) const noexcept;
    StreamInputPolicy resolveCreatePolicy(const HostCapabilitiesState& caps, DeviceRole callerRole,
                                          StreamTransport transport,
                                          std::optional<InputControlMode> requested) const noexcept;

    static bool canTakeOver(DeviceRole callerRole) noexcept {
        return callerRole == DeviceRole::Admin;
    }
    static bool canModifyStream(DeviceRef caller, DeviceRole callerRole,
                                const StreamEntry& stream) noexcept {
        return caller == 0U || stream.ownerDevice == caller || callerRole == DeviceRole::Admin;
    }
    static bool canCloseApp(DeviceRef caller, DeviceRole callerRole,
                            const std::vector<ManagedStream>& streams) noexcept;

    DomainError applyInputPolicy(DeviceRef caller, DeviceRole callerRole, StreamEntry& stream,
                                 InputControlMode requestedMode, DomainEffects& effects) const;

    // Returns DomainError::None on success (with `changed` true if state actually flipped).
    DomainError applyPanicMute(DeviceRole callerRole, bool muted,
                               std::vector<ManagedStream>& streams, DomainEffects& effects,
                               bool& changed);

  private:
    bool panicMutedGuests_ = false;
};

} // namespace satellite::screen
