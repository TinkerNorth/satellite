// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/input_governance.h"

namespace satellite::screen {

namespace {
bool inputModeRankAtMost(InputControlMode target, InputControlMode current) noexcept {
    return static_cast<uint8_t>(target) <= static_cast<uint8_t>(current);
}
} // namespace

StreamInputPolicy InputGovernance::defaultInputPolicyFor(const HostCapabilitiesState& caps,
                                                         DeviceRole role) const noexcept {
    if (role == DeviceRole::Admin) {
        return StreamInputPolicy::fromMode(InputControlMode::Interactive);
    }
    if (panicMutedGuests_) { return StreamInputPolicy::fromMode(InputControlMode::ViewOnly); }
    return StreamInputPolicy::fromMode(caps.autoApproveGuestGamepad ? InputControlMode::GamepadOnly
                                                                    : InputControlMode::ViewOnly);
}

StreamInputPolicy
InputGovernance::resolveCreatePolicy(const HostCapabilitiesState& caps, DeviceRole callerRole,
                                     StreamTransport transport,
                                     std::optional<InputControlMode> requested) const noexcept {
    if (transport == StreamTransport::CastWebRtc) {
        return StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
    }
    StreamInputPolicy policy = defaultInputPolicyFor(caps, callerRole);
    if (requested.has_value()) {
        if (callerRole == DeviceRole::Admin || inputModeRankAtMost(*requested, policy.mode)) {
            policy = StreamInputPolicy::fromMode(*requested);
        }
    }
    return policy;
}

bool InputGovernance::canCloseApp(DeviceRef caller, DeviceRole callerRole,
                                  const std::vector<ManagedStream>& streams) noexcept {
    if (caller == 0U || callerRole == DeviceRole::Admin) { return true; }
    for (const ManagedStream& ms : streams) {
        if (ms.entry.ownerDevice == caller &&
            ms.entry.inputPolicy.mode == InputControlMode::Interactive) {
            return true;
        }
    }
    return false;
}

DomainError InputGovernance::applyInputPolicy(DeviceRef caller, DeviceRole callerRole,
                                              StreamEntry& stream, InputControlMode requestedMode,
                                              DomainEffects& effects) const {
    if (callerRole != DeviceRole::Admin) {
        if (stream.ownerDevice != caller) { return DomainError::Forbidden; }
        if (!inputModeRankAtMost(requestedMode, stream.inputPolicy.mode)) {
            return DomainError::Forbidden;
        }
    }
    if (panicMutedGuests_ && stream.ownerRole == DeviceRole::Guest &&
        requestedMode != InputControlMode::ViewOnly) {
        return DomainError::Forbidden;
    }
    stream.inputPolicy = StreamInputPolicy::fromMode(requestedMode);
    stream.prePanicMode = requestedMode;
    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    effects.push_back(syncPol);
    return DomainError::None;
}

DomainError InputGovernance::applyPanicMute(DeviceRole callerRole, bool muted,
                                            std::vector<ManagedStream>& streams,
                                            DomainEffects& effects, bool& changed) {
    changed = false;
    if (callerRole != DeviceRole::Admin) { return DomainError::Forbidden; }
    if (panicMutedGuests_ == muted) { return DomainError::None; }
    panicMutedGuests_ = muted;
    for (ManagedStream& ms : streams) {
        StreamEntry& s = ms.entry;
        if (s.ownerRole != DeviceRole::Guest) { continue; }
        if (muted) {
            s.prePanicMode = s.inputPolicy.mode;
            s.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
        } else {
            s.inputPolicy = StreamInputPolicy::fromMode(s.prePanicMode);
        }
    }
    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    effects.push_back(syncPol);
    changed = true;
    return DomainError::None;
}

} // namespace satellite::screen
