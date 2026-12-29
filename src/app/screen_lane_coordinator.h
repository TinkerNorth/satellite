// SPDX-License-Identifier: LGPL-3.0-or-later

// Native UDP & Cast lane lifecycle collaborator for ScreenService.
// Owns ScreenLanes + minimal StreamCredentials (deleting the shadow `streams_`
// map that duplicated StreamParams/QuickSettings from ScreenDomain!), UDP bind
// retry backoff, destination updates, closed-lane reclamation, and sender watchdog.
// Zero internal locks (uses caller-held `screen.state`).
#pragma once

#include "app/screen_worker_context.h"
#include "core/ports.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_crypto_port.h"
#include "core/screen/screen_domain.h"
#include "core/tracked_mutex.h"
#include "net/screen_lanes.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

struct StreamCredentials {
    DeviceRef device = 0U;
    StreamSalt salt{};
    ViewerTag viewerTag{};
};

struct LaneDeviceInfo {
    CryptoKey pairingKey{};
    uint32_t ipv4 = 0U;
};

class ScreenLaneCoordinator {
  public:
    ScreenLaneCoordinator(IMediaSocket& socket, GfMultiplyAdd parityKernel, PictureLink::Wake wake,
                          IScreenCryptoPort& crypto, SilenceLimits silence,
                          std::chrono::milliseconds udpPortFrees, ILogPort& log);

    ScreenLanes& lanes() noexcept { return lanes_; }
    const ScreenLanes& lanes() const noexcept { return lanes_; }
    const std::map<uint32_t, StreamCredentials>& credentialsLocked() const noexcept {
        return creds_;
    }
    const StreamCredentials* findCredentialsLocked(uint32_t streamId) const noexcept;

    uint16_t port() const noexcept { return lanes_.port(); }
    const LaneCounters& counters() const noexcept { return lanes_.counters(); }
    bool portTaken() const noexcept { return portTaken_.load(std::memory_order_seq_cst); }
    bool senderStuck() const noexcept { return senderStuck_.load(std::memory_order_seq_cst); }
    bool hasRoomLocked() const noexcept { return lanesUp_ && lanes_.liveCount() < MAX_LANES; }
    uint32_t freshStreamIdLocked(const ScreenDomain& domain) const;

    // ---- Caller-locked (`screen.state`) stream lane lifecycle ----
    void makeNativeLaneLocked(uint32_t streamId, DeviceRef deviceRef,
                              const LaneDeviceInfo* deviceInfo, const StreamParams& params,
                              const QuickSettings& qs, const ViewerSalt& vSalt);
    void applyNativeLaneEffectLocked(const DomainEffect& effect,
                                     const std::function<const LaneDeviceInfo*(DeviceRef)>& lookupDevice);
    void eraseCredentialsLocked(uint32_t streamId) { creds_.erase(streamId); }
    void setRateTuningLocked(uint32_t streamId, const QuickSettings& qs);

    // ---- ScreenWorker lifecycle & watchdog (acquires caller's `screen.state` internally) ----
    bool leaveLanes(bool forAnotherPort, TrackedMutex& mutex,
                    const std::function<void()>& stopEverywhere,
                    const std::function<void()>& detachAllPipelines);

    // Returns true if portTaken_ flipped (caller should notify session policy).
    bool convergeLanes(bool wanted, uint16_t configuredPort, TrackedMutex& mutex,
                       const std::function<void()>& stopEverywhere,
                       const std::function<void()>& detachAllPipelines);

    void clearBindRetry() noexcept { bindAgainAt_.reset(); }

    void tellDestinations(TrackedMutex& mutex,
                          const std::function<void(const std::function<void()>&)>& runOnPort);

    // Returns true if senderStuck_ flipped (caller should notify session policy).
    bool watchSender(TrackedMutex& mutex);

    std::optional<ScreenClock::time_point> nextWakeDeadline(ScreenClock::time_point now) const noexcept;

  private:
    void note(LogLevel level, const std::string& message) const;

    IMediaSocket& socket_;
    IScreenCryptoPort& crypto_;
    const SilenceLimits silence_;
    const std::chrono::milliseconds udpPortFrees_;
    ILogPort& log_;

    ScreenLanes lanes_;
    std::map<uint32_t, StreamCredentials> creds_;
    bool lanesUp_ = false;
    uint16_t portAsked_ = 0U;
    std::optional<ScreenClock::time_point> bindAgainAt_;
    std::optional<ScreenClock::time_point> stopBy_;
    std::vector<MediaAddress> toldDestinations_;
    uint64_t lastTurns_ = 0ULL;
    ScreenClock::time_point lastTurnAt_ = ScreenClock::now();
    std::atomic<bool> portTaken_{false};
    std::atomic<bool> senderStuck_{false};
};

} // namespace satellite::screen
