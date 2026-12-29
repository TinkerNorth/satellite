// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/cast_host.h"

#include "adapters/cast/cast_control.h"
#include "app/app_state.h"
#include "core/config_store.h"
#include "net/cast_development.h"
#include "net/cast_querier.h"
#include "net/local_iface.h"
#include "net/machine_id.h"

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace satellite::cast {

namespace {

int64_t wallClockS() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::vector<uint32_t> whereToAsk(const CastDevelopment& development) {
    if (development.nowhereElse) return addressesToAskOn({}, {}, true);
    return addressesToAskOn(enumerateInterfaces(false), g_configStore->current()->networkInterface,
                            development.onThisPc);
}

} // namespace

std::unique_ptr<screen::ICastPort> castPort(std::string_view version,
                                            std::shared_ptr<ICastMedia> media) {
    if (!media) return nullptr;
    const CastDevelopment development = castDevelopment(version);
    CastControlSetup setup;
    setup.search.where = [run = development] { return whereToAsk(run); };
    setup.search.loopback = development.onThisPc;
    setup.anchors = castAnchors(development.extraRoot);
    setup.machineId = ensureMachineId();
    setup.wallClockS = wallClockS;
    setup.media = std::move(media);
    setup.maxReconnectRetries = 3U; // WEB-CAST-06: bounded 1s/2s/4s reconnect backoff
    return std::make_unique<CastControl>(std::move(setup));
}

} // namespace satellite::cast
