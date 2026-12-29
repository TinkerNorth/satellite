// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-ordered bridge between CastControl (CastControl thread) and ScreenService
// (ScreenWorker thread). Implements ICastMedia using one leaf TrackedMutex ("cast.media")
// that is never held across any callback or blocking call.
#pragma once

#include "core/cast/cast_media_port.h"
#include "core/tracked_mutex.h"
#include "core/sys/timed_wake.h"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace satellite::cast {

class CastMediaBridge final : public ICastMedia {
  public:
    enum class CommandKind : uint8_t { TakeOffer, SetSound, Drop };

    struct Command {
        CommandKind kind = CommandKind::Drop;
        screen::CastRef device = 0;
        OfferedStream offered;
        bool sound = false;
    };

    CastMediaBridge() = default;
    ~CastMediaBridge() override = default;
    CastMediaBridge(const CastMediaBridge&) = delete;
    CastMediaBridge& operator=(const CastMediaBridge&) = delete;

    // ICastMedia (called on CastControl thread or during CastControl construction/destruction).
    void listen(ICastAnswers* answers) override;
    void takeOffer(screen::CastRef device, const OfferedStream& stream) override;
    void takeCandidate(screen::CastRef device, const StreamCandidate& candidate) override;
    void setSound(screen::CastRef device, bool sound) override;
    void drop(screen::CastRef device) override;

    // ScreenService attaches its heap-owned worker wake on construction and clears it before
    // destruction.
    void attachWake(std::shared_ptr<satellite::TimedWake> wake);

    // Drains queued commands on ScreenWorker.
    std::vector<Command> takeCommands();

    // Sends media answers / stream loss back to CastControl without holding any lock.
    void sendAnswer(screen::CastRef device, std::string stream, std::string sdp);
    void sendLoseStream(screen::CastRef device, std::string stream);

  private:
    void pushCommand(Command command);

    TrackedMutex mutex_{"cast.media"};
    std::condition_variable_any cv_;
    ICastAnswers* answers_ = nullptr;
    uint32_t answersInFlight_ = 0;
    std::shared_ptr<satellite::TimedWake> wake_;
    std::vector<Command> commands_;
};

} // namespace satellite::cast
