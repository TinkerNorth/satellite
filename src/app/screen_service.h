// SPDX-License-Identifier: LGPL-3.0-or-later

// The owner of the PC's screen. It holds the only copy of the state
// (core/screen/screen_director.h) under one lock, turns what the state asks for
// into streams on the lane and calls on the ports, and moves the screen epoch.
//
// Two kinds of caller. Route threads and events change the state and the table of
// streams, and return: neither ever waits for a platform call. One worker thread
// makes every call on the ports, in order and with no lock held, and watches that
// the picture keeps moving. docs/ARCHITECTURE.md, "Screen".
#pragma once

#include "adapters/screen/pc_sound_feed.h"
#include "core/ports.h"
#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_director.h"
#include "core/screen/screen_epoch.h"
#include "core/screen/sound_port.h"
#include "core/tracked_mutex.h"
#include "net/screen_lanes.h"
#include "net/timed_wake.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class SessionService;

namespace satellite::screen {

struct ScreenPorts {
    IPicturePort& picture;
    ISoundPort& sound;
    IAppsPort& apps;
    ICastPort& cast;
    IKeepAwakePort& keepAwake;
    IMediaSocket& socket;
};

struct ScreenSettings {
    // Atomics behind both: read on any thread, also under the session service's lock.
    std::function<bool()> allowed;
    std::function<uint16_t()> port;
};

// A paired device that proved its key, and the address it asked from.
struct ScreenCaller {
    std::string deviceId;
    std::string name;
    CryptoKey pairingKey{};
    uint32_t ipv4 = 0; // network byte order
};

struct ScreenRequest {
    std::string app;
    PictureTarget video = PictureTarget::None;
    std::string castTarget; // for PictureTarget::Cast
    SoundTarget audio = SoundTarget::None;
    uint32_t keep = 0;
    std::optional<ViewerDescriptor> viewer;
};

enum class ScreenAnswer : uint8_t {
    Ok,
    UnknownApp,
    UnknownTarget,
    ViewerNeeded,
    NothingPlayable,
    NotGranted, // the device has no session that may see the screen
    NotReady,   // the lane is not up, or had no room for a stream for a second
};

struct ShownApp {
    FoundApp app;
    bool closing = false; // asked to close, and still running
};

// What one device may read of the state, with the strings the state does not hold.
struct ScreenDocument {
    ScreenView view;
    std::vector<ShownApp> apps; // in the order to show them
    std::optional<FoundApp> app;
    std::optional<CastDevice> cast;
    std::string endedApp; // the id, for view.ended
    StreamSalt salt{};
    ViewerTag viewerTag{};
    uint16_t port = 0;
};

// What the operator reads: their own PC, so devices and apps are named.
struct ScreenOverview {
    struct Viewer {
        std::string deviceId;
        std::string name;
        uint32_t stream = 0;
        StreamParams params;
        bool opened = false;
        uint64_t bitsPerSecond = 0;
        uint32_t roundTripUs = 0;
        uint32_t lossPerMillion = 0;
        uint64_t framesSent = 0;
        uint64_t bytesSent = 0;
        uint32_t encodeUs = 0;
        uint32_t sentFps = 0;    // measured: the frames sent in the last second
        uint32_t orderedFps = 0; // the most the PC orders now
        bool behind = false;
    };
    bool allowed = false;
    HostMediaSupport support;
    HostScreen screen;
    std::string encoder;
    std::string unavailable;      // why, in the platform's words
    std::string soundUnavailable; // the same of the sound
    uint16_t port = 0;
    size_t sendBufferBytes = 0; // the socket's room, as the system gave it
    std::vector<ShownApp> apps;
    std::optional<FoundApp> app;
    bool appStarting = false;
    std::vector<Viewer> viewers;
    std::optional<CastDevice> cast;
    CastSearch castDevices;
};

inline constexpr const char* CHECK_IN_USE = "inUse";

struct ScreenCheck {
    bool ok = false;
    std::string failedStep; // support, capture, encode, or CHECK_IN_USE
    std::string detail;     // the platform's words
    int64_t code = 0;       // and its number
    HostScreen screen;
    std::string encoder;
    VideoCodec codec = VideoCodec::H264;
    uint32_t frames = 0;
    uint32_t meanEncodeUs = 0;
    size_t sendBufferBytes = 0; // 0 while the lane is down
};

// How long the service gives the others. The contract's numbers and its own; only a
// test that would sleep through one gives another.
struct ScreenWaits {
    SilenceLimits silence;
    std::chrono::microseconds appCloses{APP_CLOSE_WAIT_US};
    // Longer than any start of a capture or an encoder; after it the call is taken
    // for one that will not return.
    std::chrono::milliseconds portReturns{8000};
    std::chrono::milliseconds udpPortFrees{5000}; // between two tries of a taken one
};

class ScreenService final : public IScreenSessionsPort {
  public:
    ScreenService(const ScreenPorts& ports, ScreenSettings settings, SessionService& sessions,
                  ScreenEpoch& epoch, ILogPort& log, GfMultiplyAdd parityKernel,
                  const ScreenWaits& waits = {});
    ~ScreenService() override;
    ScreenService(const ScreenService&) = delete;
    ScreenService& operator=(const ScreenService&) = delete;

    // Asks the ports what they can do and starts the worker. With nothing to show or
    // to hear there is no worker, no socket and no thread.
    void start();
    // Ends every stream with `Shutdown` and joins the threads.
    void stop();

    // Atomics only.
    HostMediaSupport mediaSupport() const noexcept;

    ScreenDocument view(const std::string& deviceId);
    ScreenAnswer put(const ScreenCaller& caller, const ScreenRequest& request);
    CloseResult closeApp(const std::string& deviceId, const std::string& appId);
    CastSearch castTargets();

    ScreenOverview overview();
    void stopShowing();
    // Captures and encodes for a second with no viewer. Waits for the answer.
    ScreenCheck check();
    const LaneCounters& counters() const noexcept { return lanes_.counters(); }
    size_t streamCount();
    size_t sendBufferBytes() const noexcept { return ports_.socket.sendBufferBytes(); }

    // The port in the settings may be another one now.
    void settingsChanged();

    void onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) override;
    void onScreenGrantLost(const EndedSession& session) override;
    void onScreenPolicyChanged() override;

  private:
    using Clock = std::chrono::steady_clock;

    struct Device {
        DeviceRef ref = 0;
        std::string name;
        CryptoKey pairingKey{};
        uint32_t ipv4 = 0;
        uint64_t grant = 0; // of its newest write that was taken
    };
    struct Stream {
        DeviceRef device = 0;
        StreamParams params;
        StreamSalt salt{};
        ViewerTag viewerTag{};
    };
    struct Job {
        ScreenEffectKind kind = ScreenEffectKind::StartApp;
        AppRef app = DESKTOP_APP;
        std::string appId;
        CastRef cast = 0;
        bool sound = false;
        EndReason reason = EndReason::None;
    };

    // Under the lock.
    DeviceRef refOfLocked(const std::string& deviceId);
    Device* deviceOfLocked(DeviceRef ref);
    uint32_t freshStreamIdLocked() const;
    void applyLocked(const ScreenEffects& effects);
    void makeStreamLocked(const ScreenEffect& effect);
    bool asksForSoundItCannotPlayLocked(DeviceRef caller, const ScreenRequest& request) const;
    ScreenPut resolveLocked(const ScreenRequest& request) const;
    ScreenEffects endSessionLocked(const EndedSession& session, SessionEnding how);
    bool hasRoomLocked() const;
    std::vector<ShownApp> shownAppsLocked(const ScreenView& view) const;

    // Changes the state under the lock, then says so outside it: the epoch's
    // notice when it moved, and the worker.
    void change(const std::function<ScreenEffects()>& make);
    uint64_t nowUs() const noexcept;

    void joinWorker() noexcept;

    // The worker's.
    void run();
    void runJobs();
    void refreshSupport();
    void refreshApps();
    void convergeLanes();
    void convergePicture();
    void detachPicture();
    void convergeSound();
    void detachSound();
    void convergeKeepAwake();
    void convergeCastSearch();
    void collectClosed();
    void tellDestinations();
    void watch();
    void watchSender();
    void watchPicture();
    void watchSound();
    void answerCheck();
    ScreenCheck runCheck();
    void failSound(int64_t code, const std::string& detail);
    void failStream(uint32_t stream, EndReason reason, const std::string& why);
    std::optional<Clock::time_point> nextLook();
    // Every call on a port goes through here, so one that never returns shows.
    template <typename Call> auto onPort(Call&& call);
    void note(LogLevel level, const std::string& message) const;

    ScreenPorts ports_;
    ScreenSettings settings_;
    const ScreenWaits waits_;
    SessionService& sessions_;
    ScreenEpoch& epoch_;
    ILogPort& log_;
    satellite::TimedWake wake_;
    ScreenLanes lanes_; // its control calls are made under the lock while lanesUp_
    const Clock::time_point startedAt_ = Clock::now();

    TrackedMutex mutex_{"screen.state"};
    ScreenDirector director_;
    AppTable apps_;
    std::map<std::string, Device> devices_;
    std::map<uint32_t, Stream> streams_;
    std::vector<Job> jobs_;
    std::map<CastRef, CastDevice> castKnown_;
    CastSearch castSearch_;
    bool castAsked_ = false;
    HostScreen hostScreen_;
    std::string encoderName_;
    std::string unavailable_;
    std::string soundUnavailable_;
    bool lanesUp_ = false;
    DeviceRef nextDevice_ = 1;
    std::shared_ptr<std::promise<ScreenCheck>> check_;
    std::shared_future<ScreenCheck> checkAnswer_;

    std::atomic<bool> pictureSupported_{false};
    std::atomic<bool> pictureReady_{false};
    std::atomic<bool> soundSupported_{false};
    std::atomic<bool> soundReady_{false};
    std::atomic<bool> soundFailed_{false}; // until a write asks for the sound again
    std::atomic<bool> portTaken_{false};
    std::atomic<bool> senderStuck_{false};
    std::atomic<int64_t> onPortSince_{0}; // steady clock ticks; 0: in no port
    std::atomic<bool> supportChanged_{false};
    std::atomic<bool> appsChanged_{false};
    std::atomic<bool> stopping_{false};

    // The worker's own.
    struct AttachedPicture {
        uint32_t stream = 0; // 0: the pipeline is stopped
        VideoParams video;
        PictureLink* link = nullptr;
        Clock::time_point startedAt;
    };
    AttachedPicture picture_;
    uint32_t soundStream_ = 0; // 0: the sound port is stopped
    uint8_t soundChannels_ = 0;
    std::unique_ptr<PcSoundFeed> soundFeed_;
    bool heldAwake_ = false;
    uint16_t portAsked_ = 0;
    std::optional<Clock::time_point> bindAgainAt_;
    std::optional<Clock::time_point> stopBy_;
    std::vector<MediaAddress> toldDestinations_;
    uint64_t lastTurns_ = 0;
    Clock::time_point lastTurnAt_ = Clock::now();
    uint32_t maxReferenceDistance_ = 1;

    std::thread worker_;
};

} // namespace satellite::screen
