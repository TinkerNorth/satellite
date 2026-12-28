// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/cast_media_bridge.h"

#include <mutex>
#include <utility>

namespace satellite::cast {

void CastMediaBridge::listen(ICastAnswers* answers) {
    std::unique_lock<TrackedMutex> lock(mutex_);
    answers_ = answers;
    if (answers_ == nullptr) {
        cv_.wait(lock, [this] { return answersInFlight_ == 0; });
    }
}

void CastMediaBridge::attachWake(std::shared_ptr<satellite::TimedWake> wake) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    wake_ = std::move(wake);
}

void CastMediaBridge::pushCommand(Command command) {
    std::shared_ptr<satellite::TimedWake> wake;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        commands_.push_back(std::move(command));
        wake = wake_;
    }
    if (wake) { wake->notify(); }
}

void CastMediaBridge::takeOffer(screen::CastRef device, const OfferedStream& stream) {
    Command cmd;
    cmd.kind = CommandKind::TakeOffer;
    cmd.device = device;
    cmd.offered = stream;
    pushCommand(std::move(cmd));
}

void CastMediaBridge::takeCandidate(screen::CastRef /*device*/,
                                    const StreamCandidate& /*candidate*/) {
    // ICE-lite never initiates outbound STUN checks; remote candidates are learned from
    // authenticated incoming STUN Binding Requests.
}

void CastMediaBridge::setSound(screen::CastRef device, bool sound) {
    Command cmd;
    cmd.kind = CommandKind::SetSound;
    cmd.device = device;
    cmd.sound = sound;
    pushCommand(std::move(cmd));
}

void CastMediaBridge::drop(screen::CastRef device) {
    Command cmd;
    cmd.kind = CommandKind::Drop;
    cmd.device = device;
    pushCommand(std::move(cmd));
}

std::vector<CastMediaBridge::Command> CastMediaBridge::takeCommands() {
    std::vector<Command> out;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    out.swap(commands_);
    return out;
}

void CastMediaBridge::sendAnswer(screen::CastRef device, std::string stream, std::string sdp) {
    ICastAnswers* target = nullptr;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (answers_ == nullptr) return;
        target = answers_;
        answersInFlight_++;
    }
    target->answer(device, std::move(stream), std::move(sdp));
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        answersInFlight_--;
        if (answersInFlight_ == 0 && answers_ == nullptr) cv_.notify_all();
    }
}

void CastMediaBridge::sendLoseStream(screen::CastRef device, std::string stream) {
    ICastAnswers* target = nullptr;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (answers_ == nullptr) return;
        target = answers_;
        answersInFlight_++;
    }
    target->loseStream(device, std::move(stream));
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        answersInFlight_--;
        if (answersInFlight_ == 0 && answers_ == nullptr) cv_.notify_all();
    }
}

} // namespace satellite::cast
