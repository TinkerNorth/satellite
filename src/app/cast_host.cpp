// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/cast_host.h"

#include "adapters/cast/cast_control.h"
#include "app/app_state.h"
#include "core/cast/cast_media_port.h"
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

// It takes a receiver's offer and leaves it at that.
class NoMedia final : public ICastMedia {
  public:
    void listen(ICastAnswers* /*answers*/) override {}
    void takeOffer(screen::CastRef /*device*/, const OfferedStream& /*stream*/) override {}
    void takeCandidate(screen::CastRef /*device*/, const StreamCandidate& /*candidate*/) override {}
    void setSound(screen::CastRef /*device*/, bool /*sound*/) override {}
    void drop(screen::CastRef /*device*/) override {}
};

// Nothing sends a picture to a receiver yet. A development build goes as far as the offer; a
// release offers nobody a TV that would stay dark.
std::shared_ptr<ICastMedia> media(const CastDevelopment& development) {
    if (!development.onThisPc) return nullptr;
    return std::make_shared<NoMedia>();
}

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

std::unique_ptr<screen::ICastPort> castPort(std::string_view version) {
    const CastDevelopment development = castDevelopment(version);
    std::shared_ptr<ICastMedia> sender = media(development);
    if (!sender) return nullptr;
    CastControlSetup setup;
    setup.search.where = [run = development] { return whereToAsk(run); };
    setup.search.loopback = development.onThisPc;
    setup.anchors = castAnchors(development.extraRoot);
    setup.machineId = ensureMachineId();
    setup.wallClockS = wallClockS;
    setup.media = std::move(sender);
    return std::make_unique<CastControl>(std::move(setup));
}

} // namespace satellite::cast
