// SPDX-License-Identifier: LGPL-3.0-or-later

// Quarantined Protocol v6/v7 single-picture takeover & legacy sound-route
// bridge over ScreenDomain's unified ManagedStream table.
#pragma once

#include "core/screen/app_session_state.h"
#include "core/screen/display_catalog.h"
#include "core/screen/ended_stream_log.h"
#include "core/screen/input_governance.h"
#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace satellite::screen {

struct DomainLegacyPutOutcome {
    PutResult result = PutResult::Ok;
    bool asksForSound = false;
    DomainEffects effects;
};

struct LegacyBridgeContext {
    HostCapabilitiesState& caps;
    bool& soundFailed;
    DisplayCatalog& displays;
    AppSessionState& apps;
    InputGovernance& governance;
    EndedStreamLog& ended;
    std::vector<ManagedStream>& streams;
    std::function<void(size_t, EndReason, bool, DomainEffects&)> eraseStream;
    std::function<void()> bumpEpoch;
};

class LegacyScreenBridge {
  public:
    DomainLegacyPutOutcome cmdLegacyPut(LegacyBridgeContext& ctx, DeviceRef caller,
                                        std::string_view callerDeviceId,
                                        std::string_view callerDeviceName, DeviceRole callerRole,
                                        const ScreenPut& write, uint32_t freshStreamId,
                                        uint64_t nowUs, uint32_t freshCastStreamId);

    DomainEffects onHostScreenChanged(LegacyBridgeContext& ctx, uint32_t freshStreamId);

    void syncFromStreams(const std::vector<ManagedStream>& streams, AppSessionState& apps) noexcept;

    void clearAll() noexcept {
        picture_ = {};
        sound_ = {};
        route_ = {};
        castSender_ = 0U;
    }

    bool hasLegacyPlace() const noexcept {
        return picture_.kind != Place::Kind::None || sound_.kind != Place::Kind::None;
    }

    void clearDedicatedSoundFor(DeviceRef owner) noexcept {
        if (route_.kind == SoundRouteKind::Device && route_.holder == owner) {
            route_ = {SoundRouteKind::None, 0U};
            sound_ = {};
        }
    }

    bool clearCastPlaceIf(CastRef castRef) noexcept {
        if (picture_ != Place{Place::Kind::Cast, castRef}) { return false; }
        picture_ = {};
        if (sound_ == Place{Place::Kind::Cast, castRef}) { sound_ = {}; }
        castSender_ = 0U;
        return true;
    }

    bool clearSoundPlace() noexcept {
        if (sound_.kind == Place::Kind::None) { return false; }
        sound_ = {};
        return true;
    }

    ScreenPlaces places() const noexcept { return {picture_, sound_, castSender_}; }
    SoundRoute soundRoute() const noexcept { return route_; }
    Place picturePlace() const noexcept { return picture_; }
    Place soundPlace() const noexcept { return sound_; }
    DeviceRef castSender() const noexcept { return castSender_; }

  private:
    Place picture_{};
    SoundRoute route_{};
    Place sound_{};
    DeviceRef castSender_ = 0U;
};

} // namespace satellite::screen
