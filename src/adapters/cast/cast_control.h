// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC as the sender of its picture to Cast devices: the screen's Cast port on a thread of
// its own. That thread, "Cast control", searches the network while somebody asks, keeps the
// links to the devices alive, and sleeps in one place until there is something to do. Whoever
// calls the port leaves a message and goes on; whoever listens to it is called with no lock
// held. The picture itself never passes here, and none of its threads can hold this one up
// (docs/ARCHITECTURE.md, "The Cast sender").
#pragma once

#include "core/cast/cast_media_port.h"
#include "core/cast/cast_session.h"
#include "core/screen/cast_port.h"
#include "core/tracked_mutex.h"
#include "net/cast_device_auth.h"
#include "net/cast_roster.h"
#include "net/cast_search.h"
#include "net/socket_wait.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace satellite::cast {

struct CastControlSetup {
    CastSearchSetup search;
    CastAnchors anchors;                 // whom a device's proof has to lead to
    std::string machineId;               // makes the devices' targets this PC's own
    std::function<int64_t()> wallClockS; // for the dates of certificates
    std::shared_ptr<ICastMedia> media;
    uint8_t maxReconnectRetries = 0U; // production castPort() sets 3 (1s/2s/4s backoff)
};

class CastControl final : public screen::ICastPort, public ICastAnswers {
  public:
    explicit CastControl(CastControlSetup setup);
    ~CastControl() override;
    CastControl(const CastControl&) = delete;
    CastControl& operator=(const CastControl&) = delete;

    bool supported() const override { return true; }
    screen::CastSearch search() override;
    screen::CastSearch found() const override;
    void start(screen::CastRef device, uint32_t play, bool sound) override;
    void startWith(screen::CastRef device, uint32_t play, bool sound, StreamOverlayMode overlay,
                   std::optional<screen::CaptureStrategy> captureStrategy,
                   bool hostSoundCapable = true,
                   const std::optional<LaunchAppInfo>& app = std::nullopt,
                   std::optional<uint32_t> viewerCount = std::nullopt) override;
    void setSound(screen::CastRef device, bool sound) override;
    void setOverlay(screen::CastRef device, StreamOverlayMode overlay) override;
    void prepareApp(screen::CastRef device, const LaunchAppInfo& app) override;
    void sendNotice(screen::CastRef device, const std::string& kind, const std::string& text,
                    uint32_t durationMs = 4000U,
                    std::optional<uint32_t> viewerCount = std::nullopt) override;
    void stop(screen::CastRef device, screen::EndReason reason) override;
    std::optional<screen::CastPicture> picture(screen::CastRef device) const override;
    void close() override;
    void setFailedCallback(FailedCallback failed) override { failed_ = std::move(failed); }
    void setChangeCallback(std::function<void()> changed) override {
        changed_ = std::move(changed);
    }

    void answer(screen::CastRef device, std::string stream, std::string sdp) override;
    void addCandidate(screen::CastRef device, std::string stream, IceCandidate candidate) override;
    void loseStream(screen::CastRef device, std::string stream) override;

    // How often the thread woke, for the test that it sleeps.
    uint64_t turns() const noexcept { return turns_.load(std::memory_order_relaxed); }

  private:
    class Duty;

    // What the thread is to do about one device.
    struct Order {
        screen::CastRef device = 0;
        CastEvent event;
        uint32_t play = 0; // of PlayAsked
    };
    struct Orders {
        std::vector<Order> list;
        bool search = false;
        bool close = false;
    };
    // What the thread has to say, for whoever asks.
    struct Report {
        screen::CastSearch search;
        std::map<screen::CastRef, screen::CastPicture> pictures;
        bool operator==(const Report&) const = default;
    };

    void begin();
    void run();
    void post(Order order);
    Orders takeOrders();
    void publish(Report report);

    const CastControlSetup setup_;
    FailedCallback failed_;
    std::function<void()> changed_;

    mutable TrackedMutex mutex_{"cast.control"};
    bool running_ = false;
    Orders orders_;
    Report report_;

    // The thread's own while it runs. It outlives the thread, so that no device ever gets the
    // number of another.
    CastRoster roster_;
    net::SocketWait wait_;
    std::atomic<uint64_t> turns_{0};
    std::thread thread_;
};

} // namespace satellite::cast
