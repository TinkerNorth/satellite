// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_lane_coordinator.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {
constexpr auto SENDER_STUCK_AFTER = 2s;
constexpr auto RECLAIM_AGAIN_AFTER = 20ms;
constexpr auto LAST_WORDS = 300ms;
} // namespace

ScreenLaneCoordinator::ScreenLaneCoordinator(IMediaSocket& socket, GfMultiplyAdd parityKernel,
                                             PictureLink::Wake wake, IScreenCryptoPort& crypto,
                                             SilenceLimits silence,
                                             std::chrono::milliseconds udpPortFrees, ILogPort& log)
    : socket_(socket), crypto_(crypto), silence_(silence), udpPortFrees_(udpPortFrees), log_(log),
      lanes_(socket, parityKernel, wake) {}

void ScreenLaneCoordinator::note(LogLevel level, const std::string& message) const {
    log_.logMsg(level, "screen", message);
}

const StreamCredentials* ScreenLaneCoordinator::findCredentialsLocked(
    uint32_t streamId) const noexcept {
    if (const auto it = creds_.find(streamId); it != creds_.end()) { return &it->second; }
    return nullptr;
}

uint32_t ScreenLaneCoordinator::freshStreamIdLocked(const ScreenDomain& domain) const {
    uint32_t id = 0U;
    while (id == 0U || lanes_.find(id) != nullptr || creds_.contains(id) ||
           domain.findStream(id) != nullptr) {
        id = nativeStreamId(crypto_.randomU32());
    }
    return id;
}

void ScreenLaneCoordinator::makeNativeLaneLocked(uint32_t streamId, DeviceRef deviceRef,
                                                 const LaneDeviceInfo* deviceInfo,
                                                 const StreamParams& params,
                                                 const QuickSettings& qs, const ViewerSalt& vSalt) {
    StreamCredentials& cred = creds_[streamId];
    cred.device = deviceRef;
    crypto_.randomBytes(cred.salt.data(), cred.salt.size());
    if (deviceInfo == nullptr) { return; }
    cred.viewerTag = crypto_.viewerTag(vSalt);
    const auto key = [&](MediaDirection direction) {
        return crypto_.deriveMediaKey(deviceInfo->pairingKey, cred.salt, vSalt, direction,
                                      streamId);
    };
    LaneSetup setup;
    setup.streamId = streamId;
    setup.cipher = params.cipher;
    setup.hostToClient = key(MediaDirection::HostToClient);
    setup.clientToHost = key(MediaDirection::ClientToHost);
    setup.viewer = {deviceInfo->ipv4, params.viewerPort};
    setup.wireless = params.reportEveryFrames > 1U;
    setup.sound = params.audioChannels != 0U;
    setup.silence = silence_;
    const bool opened = lanes_.open(setup) != nullptr;
    crypto_.secureZero(setup.hostToClient.data(), setup.hostToClient.size());
    crypto_.secureZero(setup.clientToHost.data(), setup.clientToHost.size());
    if (opened) {
        lanes_.setPictureRateTuning(streamId, userCapBpsFor(qs.maxBitrateKbps),
                                    qs.pacingMode.value_or(PacingMode::Balanced));
    }
    note(opened ? LogLevel::INFO : LogLevel::WARN,
         "Stream " + std::to_string(streamId) + (opened ? " offered" : " found no room"));
}

void ScreenLaneCoordinator::applyNativeLaneEffectLocked(
    const DomainEffect& effect,
    const std::function<const LaneDeviceInfo*(DeviceRef)>& lookupDevice) {
    if (effect.kind == DomainEffectKind::OpenNativeLane ||
        effect.kind == DomainEffectKind::ReplaceNativeLane) {
        const LaneDeviceInfo* dev = lookupDevice ? lookupDevice(effect.device) : nullptr;
        makeNativeLaneLocked(effect.streamId, effect.device, dev, effect.params,
                             effect.quickSettings, effect.viewerSalt);
        return;
    }
    if (effect.kind == DomainEffectKind::CloseNativeLane) {
        lanes_.end(effect.streamId, effect.reason);
        creds_.erase(effect.streamId);
        note(LogLevel::INFO, "Stream " + std::to_string(effect.streamId) +
                                 " ended: " + endReasonName(effect.reason));
        return;
    }
    if (effect.kind == DomainEffectKind::UpdateNativeLaneSound) {
        lanes_.setSound(effect.streamId, effect.sound);
        return;
    }
    if (effect.kind == DomainEffectKind::UpdateNativeLaneRateTuning) {
        setRateTuningLocked(effect.streamId, effect.quickSettings);
    }
}

void ScreenLaneCoordinator::setRateTuningLocked(uint32_t streamId, const QuickSettings& qs) {
    lanes_.setPictureRateTuning(streamId, userCapBpsFor(qs.maxBitrateKbps),
                                qs.pacingMode.value_or(PacingMode::Balanced));
}

bool ScreenLaneCoordinator::leaveLanes(bool forAnotherPort, TrackedMutex& mutex,
                                       const std::function<void()>& stopEverywhere,
                                       const std::function<void()>& detachAllPipelines) {
    if (!stopBy_) {
        if (forAnotherPort && stopEverywhere) { stopEverywhere(); }
        stopBy_ = ScreenClock::now() + LAST_WORDS;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex);
        lanesUp_ = false;
        if (lanes_.liveCount() != 0U && ScreenClock::now() < *stopBy_) { return false; }
    }
    if (detachAllPipelines) { detachAllPipelines(); }
    lanes_.stop();
    toldDestinations_.clear();
    const std::lock_guard<TrackedMutex> lock(mutex);
    lanes_.clear();
    stopBy_.reset();
    return true;
}

bool ScreenLaneCoordinator::convergeLanes(bool wanted, uint16_t configuredPort, TrackedMutex& mutex,
                                          const std::function<void()>& stopEverywhere,
                                          const std::function<void()>& detachAllPipelines) {
    const bool moves = configuredPort != portAsked_;
    if (lanes_.running() && (!wanted || moves) &&
        !leaveLanes(wanted, mutex, stopEverywhere, detachAllPipelines)) {
        return false;
    }
    if (!wanted) {
        bindAgainAt_.reset();
        portTaken_.store(false, std::memory_order_seq_cst);
        return false;
    }
    stopBy_.reset();
    if (lanes_.running()) {
        const std::lock_guard<TrackedMutex> lock(mutex);
        lanesUp_ = true;
        return false;
    }
    if (!moves && bindAgainAt_ && ScreenClock::now() < *bindAgainAt_) { return false; }
    std::string error;
    portAsked_ = configuredPort;
    if (lanes_.start(configuredPort, error)) {
        bindAgainAt_.reset();
        lastTurnAt_ = ScreenClock::now();
        note(LogLevel::INFO, "Listening on UDP port " + std::to_string(lanes_.port()));
        const std::lock_guard<TrackedMutex> lock(mutex);
        lanesUp_ = true;
    } else {
        bindAgainAt_ = ScreenClock::now() + udpPortFrees_;
        if (moves || !portTaken_.load(std::memory_order_seq_cst)) {
            note(LogLevel::ERR, "UDP port " + std::to_string(configuredPort) +
                                    " cannot be opened for the screen: " + error);
        }
    }
    const bool taken = !lanes_.running();
    return portTaken_.exchange(taken, std::memory_order_seq_cst) != taken;
}

void ScreenLaneCoordinator::tellDestinations(
    TrackedMutex& mutex, const std::function<void(const std::function<void()>&)>& runOnPort) {
    std::vector<MediaAddress> to;
    {
        const std::lock_guard<TrackedMutex> lock(mutex);
        to = lanes_.destinations();
    }
    if (to == toldDestinations_) { return; }
    if (runOnPort) {
        runOnPort([&] { socket_.setDestinations(to); });
    } else {
        socket_.setDestinations(to);
    }
    toldDestinations_ = std::move(to);
}

bool ScreenLaneCoordinator::watchSender(TrackedMutex& mutex) {
    bool active = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex);
        active = lanes_.running() && (lanes_.liveCount() != 0U || lanes_.hasCast());
    }
    if (!active) {
        lastTurnAt_ = ScreenClock::now();
        lastTurns_ = lanes_.senderTurns();
        return senderStuck_.exchange(false, std::memory_order_seq_cst);
    }
    const uint64_t turns = lanes_.senderTurns();
    if (turns != lastTurns_) {
        lastTurns_ = turns;
        lastTurnAt_ = ScreenClock::now();
        return senderStuck_.exchange(false, std::memory_order_seq_cst);
    }
    if (ScreenClock::now() - lastTurnAt_ < SENDER_STUCK_AFTER) { return false; }
    if (!senderStuck_.exchange(true, std::memory_order_seq_cst)) {
        note(LogLevel::ERR, "The screen's sender stopped moving");
        return true;
    }
    return false;
}

std::optional<ScreenClock::time_point>
ScreenLaneCoordinator::nextWakeDeadline(ScreenClock::time_point now) const noexcept {
    std::optional<ScreenClock::time_point> next;
    const auto by = [&next](ScreenClock::time_point at) { next = next ? std::min(*next, at) : at; };
    if (lanes_.retiredCount() != 0U) { by(now + RECLAIM_AGAIN_AFTER); }
    if (bindAgainAt_) { by(*bindAgainAt_); }
    if (stopBy_) { by(*stopBy_); }
    return next;
}

} // namespace satellite::screen
