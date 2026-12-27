// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's screen: the current app, where the picture and the sound are, and the
// streams that carry them (docs/contract.md, "Screen, sound and apps"). Events in,
// effects out; it starts no app and opens no socket.
//
// Apps, devices and Cast devices are opaque numbers its owner hands out. No name and no
// id string enters this class, and a view says only `self`, `other`, `cast` or
// `none`, so nothing it returns can tell one client about another.
#pragma once

#include "core/screen/app_close_policy.h"
#include "core/screen/effect_list.h"
#include "core/screen/media_wire.h"
#include "core/screen/screen_epoch.h"
#include "core/screen/sound_route.h"
#include "core/screen/stream_params.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

// An app is a number its owner hands out, like a device: its id, kind and name
// stay with the owner (core/screen/app_table.h). 0 is the PC as it is, which
// nothing starts and nothing can exit.
using AppRef = uint8_t;
inline constexpr AppRef DESKTOP_APP = 0;
inline constexpr size_t MAX_APPS = 16;
inline constexpr AppRef UNLISTED_APP = 0xFF; // an id the host does not list

struct AppPresence {
    bool installed = false; // listed: found on this PC now
    bool running = false;
    bool operator==(const AppPresence&) const = default;
};
// Indexed by AppRef. Whatever a detector says, the desktop is installed and running.
using AppPresences = std::array<AppPresence, MAX_APPS>;
using AppFlags = std::array<bool, MAX_APPS>;
using AppCloseStates = std::array<AppCloseState, MAX_APPS>;

using CastRef = uint32_t; // 0 is no Cast device

enum class PictureTarget : uint8_t { None, Self, Cast };

// What a person changed. A part that is left out stays as it is.
struct ScreenPut {
    std::optional<AppRef> app; // may be UNLISTED_APP
    std::optional<PictureTarget> video;
    CastRef cast = 0; // for PictureTarget::Cast; 0: a target the host does not list
    std::optional<SoundTarget> audio;
    uint32_t keep = 0;
    std::optional<ViewerDescriptor> viewer;
    std::optional<QuickSettings> quickSettings;
};

enum class PutResult : uint8_t {
    Ok,
    UnknownApp,
    UnknownTarget,
    ViewerNeeded,
    NothingPlayable, // no codec the viewer decodes is one the host encodes, or no sound it plays
};

enum class CloseResult : uint8_t {
    Ok, // asked, stopped before it had started, or not running to begin with
    UnknownApp,
    NotClosable, // the desktop
};

enum class ScreenEffectKind : uint8_t {
    StartApp,        // app
    BringAppForward, // app
    AskAppToClose,   // app, force
    CancelAppStart,  // app, force
    MakeStream,      // stream, device, params; replaces: the stream it follows, or 0
    EndStream,       // stream, reason
    SetSound,        // stream, params: AUDIO starts or stops on it
    SetPicture,      // stream, params: VIDEO starts or stops on it
    UpdatePicture,   // stream, params: live in-place VideoParams update on same streamId
    StartCast,       // cast, sound
    SetCastSound,    // cast, sound
    StopCast,        // cast, reason
};

struct ScreenEffect {
    ScreenEffectKind kind = ScreenEffectKind::EndStream;
    AppRef app = DESKTOP_APP;
    uint32_t stream = 0;
    uint32_t replaces = 0;
    DeviceRef device = 0;
    CastRef cast = 0;
    bool sound = false;
    bool force = false; // AskAppToClose / CancelAppStart
    EndReason reason = EndReason::None;
    StreamParams params;
    QuickSettings quickSettings;
    ViewerSalt viewerSalt{}; // MakeStream's
};

using ScreenEffects = EffectList<ScreenEffect, 10>;

enum class Where : uint8_t { None, Self, Other, Cast };

// What an ending was. `Sound`: one the device held alone.
enum class EndedWhat : uint8_t { Picture, Sound };

struct ScreenView {
    struct Stream {
        uint32_t id = 0;
        StreamParams params;
    };
    struct Ended {
        EndReason reason = EndReason::None;
        EndedWhat what = EndedWhat::Picture;
        std::optional<AppRef> app;
        uint32_t epoch = 0;
    };

    uint32_t epoch = 0;
    AppPresences apps{};
    AppFlags closing{}; // asked to close, and still running
    AppCloseStates closeState{};
    std::optional<AppRef> app;
    bool appStarting = false;
    Where video = Where::None;
    Where audio = Where::None;
    SoundRouteKind soundRoute = SoundRouteKind::Picture;
    CastRef cast = 0;       // when either is on a Cast device
    bool castIsOwn = false; // and this device sent it there
    std::optional<Stream> stream;
    std::optional<Ended> ended;
};

// Where the picture and the sound are, by the numbers their owner gave: for the PC's own
// operator, who may read which device it is.
struct ScreenPlaces {
    Place picture;
    Place sound;
    DeviceRef castSender = 0; // whose viewing a picture on a Cast device is
    bool operator==(const ScreenPlaces&) const = default;
};

// The contract's: how long an app that was asked to close is said to be closing
// before transitioning to `stillRunning` for Force close escalation (D-96).
inline constexpr uint64_t APP_CLOSE_WAIT_US = APP_CLOSE_GRACE_US;
// D-99 launcher-handoff grace: tolerate brief process exit during launcher -> game
// handoff (e.g. Steam reaper -> game exe) before treating the game as exited.
inline constexpr uint64_t LAUNCHER_HANDOFF_GRACE_US = 5'000'000;

enum class OnGameExit : uint8_t { Stop, Desktop, Launcher };

constexpr const char* onGameExitName(OnGameExit mode) noexcept {
    switch (mode) {
    case OnGameExit::Stop:
        return "stop";
    case OnGameExit::Desktop:
        return "desktop";
    case OnGameExit::Launcher:
        return "launcher";
    }
    return "desktop";
}

inline OnGameExit parseOnGameExit(std::string_view s) noexcept {
    if (s == "stop") return OnGameExit::Stop;
    if (s == "launcher") return OnGameExit::Launcher;
    return OnGameExit::Desktop;
}

enum class SessionModeKind : uint8_t { Auto, Game, Desktop };

constexpr const char* sessionModeKindName(SessionModeKind mode) noexcept {
    switch (mode) {
    case SessionModeKind::Auto:
        return "auto";
    case SessionModeKind::Game:
        return "game";
    case SessionModeKind::Desktop:
        return "desktop";
    }
    return "auto";
}

inline SessionModeKind parseSessionModeKind(std::string_view s) noexcept {
    if (s == "game") return SessionModeKind::Game;
    if (s == "desktop") return SessionModeKind::Desktop;
    return SessionModeKind::Auto;
}

// Not thread-safe: its owner calls it under one lock. The epoch moves after the
// state it stands for changed, and only when something a view shows changed.
class ScreenDirector {
  public:
    explicit ScreenDirector(ScreenEpoch& epoch, uint64_t closeWaitUs = APP_CLOSE_WAIT_US) noexcept
        : epoch_(epoch), closeWaitUs_(closeWaitUs) {
        setApps({});
    }
    ScreenDirector(const ScreenDirector&) = delete;
    ScreenDirector& operator=(const ScreenDirector&) = delete;

    struct PutOutcome {
        PutResult result = PutResult::Ok;
        bool asksForSound = false; // so one that failed is tried again
        ScreenEffects effects;
    };
    // `freshStreamId` is a new random id, used if the write makes a stream: not 0
    // and not one that is live. A refused write changes nothing.
    PutOutcome put(DeviceRef caller, const ScreenPut& write, uint32_t freshStreamId,
                   uint64_t nowUs) noexcept;
    struct CloseOutcome {
        CloseResult result = CloseResult::Ok;
        ScreenEffects effects;
    };
    // Asks a running app to close and changes nothing else: what stops, stops when
    // the app has gone. Graceful requests deduplicate during `closeWaitUs_`;
    // `force == true` always escalates immediately. One that is current and still
    // starting stops being current, emits `CancelAppStart`, and ends streams with `Closed`.
    CloseOutcome closeApp(DeviceRef caller, std::optional<AppRef> app, uint64_t nowUs,
                          bool force = false) noexcept;
    // Platform port reported immediate refusal/failure to close a running app:
    // transitions `Closing` -> `StillRunning` without waiting out the grace window.
    ScreenEffects appCloseRefused(AppRef app) noexcept;

    // D-99: configure what happens when a launched game exits naturally and how
    // long to absorb transient launcher-to-game process handoffs (default 0 in
    // pure director tests, 5 s in ScreenService).
    void setOnGameExit(OnGameExit mode) noexcept { onGameExit_ = mode; }
    OnGameExit onGameExit() const noexcept { return onGameExit_; }
    void setExitGraceUs(uint64_t graceUs) noexcept { exitGraceUs_ = graceUs; }
    void setLauncherApp(std::optional<AppRef> app) noexcept { launcherApp_ = app; }

    // An app that is no longer installed has exited, as far as the screen goes.
    // `revision` differs when the list reads differently in a way the presences do
    // not show: another order, another name.
    ScreenEffects setApps(const AppPresences& apps, uint32_t revision = 0) noexcept;
    ScreenEffects appStartFailed(AppRef app) noexcept;
    // The PC's picture or what encodes it changed; a stream it no longer fits is
    // replaced by one under `freshStreamId`.
    ScreenEffects setHostScreen(const HostScreen& host, uint32_t freshStreamId) noexcept;
    // Updates the HostScreen envelope without replacing active streams (used before a live
    // client-initiated displayStrategy put so UpdatePicture renegotiates in place).
    void updateHostScreenInPlace(const HostScreen& host) noexcept { host_ = host; }
    const HostScreen& hostScreen() const noexcept { return host_; }
    std::optional<QuickSettings> streamQuickSettings(uint32_t streamId) const noexcept;
    uint32_t activeStreamOf(DeviceRef device) const noexcept;
    ScreenEffects streamFailed(uint32_t stream, EndReason reason) noexcept;
    ScreenEffects castFailed(CastRef cast, EndReason reason) noexcept;
    // The PC's sound can or cannot be taken now. Without it no stream carries sound,
    // and a write for the sound alone has nothing to play.
    ScreenEffects setHostSound(bool available) noexcept;
    // It could not be captured or encoded: it is nowhere until a write asks for it.
    ScreenEffects soundFailed() noexcept;
    // A device is gone and did not ask to stop: its streams end, and a sound it had
    // taken goes nowhere. A picture it sent to a Cast device plays on.
    ScreenEffects sessionEnded(DeviceRef device, EndReason reason) noexcept;
    // The operator took it off this PC: its Cast picture stops too.
    ScreenEffects deviceRemoved(DeviceRef device) noexcept;
    // `Stopped` for the operator, `DisabledByHost` for the switch, `Shutdown`.
    ScreenEffects stopEverywhere(EndReason reason) noexcept;
    // The clock, for an app that does not start and an ending nobody came to read.
    // Endings are timed from the first tick that finds them, so one with no time yet
    // makes the next tick due at once.
    ScreenEffects tick(uint64_t nowUs) noexcept;
    std::optional<uint64_t> nextDueUs() const noexcept;

    // Forgets how the device's last viewing ended: it was unpaired.
    void forgetDevice(DeviceRef device) noexcept;

    // Whether the state or any record of an ending still says this app. Its number
    // must not be given to another app until it does not.
    bool names(AppRef app) const noexcept;

    ScreenView view(DeviceRef caller) const noexcept;
    ScreenPlaces places() const noexcept {
        return {state_.picture, state_.sound, state_.castSender};
    }

  private:
    // Two devices at most: one has the picture and another the sound.
    static constexpr size_t MAX_STREAMS = 2;
    static constexpr size_t MAX_ENDED = 32;

    struct Stream {
        uint32_t id = 0; // 0: the slot is free
        DeviceRef device = 0;
        // Immutable original viewer descriptor so reverting any QuickSettings knob back to Auto
        // restores the client's full native display and codec capabilities.
        ViewerDescriptor baseViewer;
        QuickSettings quickSettings;
        ViewerDescriptor viewer;
        StreamParams params;
        // The picture it was first given, or updated to via live UpdatePicture.
        std::optional<VideoParams> shape;
        // Rate-only QuickSettings (bitrate/pacing) do not alter what a view shows, so comparing
        // without quickSettings keeps epoch stable during Fast Path 1 lock-free tuning.
        bool operator==(const Stream& other) const noexcept {
            return id == other.id && device == other.device && baseViewer == other.baseViewer &&
                   viewer == other.viewer && params == other.params && shape == other.shape;
        }
    };
    struct Ended {
        DeviceRef device = 0; // 0: the slot is free
        EndReason reason = EndReason::None;
        EndedWhat what = EndedWhat::Picture;
        std::optional<AppRef> app;
        uint32_t epoch = 0;      // 0 until the move that shows it
        uint64_t lapsesAtUs = 0; // 0 until a tick
        // No view shows when it lapses, so giving it a time moves no epoch.
        bool operator==(const Ended& other) const noexcept {
            return device == other.device && reason == other.reason && what == other.what &&
                   app == other.app && epoch == other.epoch;
        }
    };
    // What a view shows and what cannot change without it, so comparing two says
    // whether the epoch moves.
    struct State {
        AppPresences apps{};
        AppFlags closing{};
        AppCloseStates closeState{};
        uint32_t appsRevision = 0;
        std::optional<AppRef> app;
        bool starting = false;
        Place picture;
        DeviceRef castSender = 0; // whose viewing a Cast picture is; 0 when there is none
        SoundRoute route;
        Place sound; // where the route leads, or nowhere when it cannot play there
        std::array<Stream, MAX_STREAMS> streams{};
        std::array<Ended, MAX_ENDED> ended{};
        bool operator==(const State&) const = default;
    };
    struct Move {
        struct LiveUpdate {
            QuickSettings quickSettings;
            ViewerDescriptor viewer;
            std::optional<VideoParams> video;
        };
        Place picture;
        SoundRoute route;
        Place sound;                            // relocate's own, from the two above
        EndReason reason = EndReason::None;     // None: a PUT, where each device's differs
        EndReason castReason = EndReason::None; // for a Cast picture, where it is another
        DeviceRef actor = 0; // the device that asked; its own ending is not recorded
        const Stream* replacement = nullptr; // the actor's new stream
        std::optional<LiveUpdate> liveUpdate;
    };

    Place pictureAfter(DeviceRef caller, const ScreenPut& write) const noexcept;
    Stream* streamOf(DeviceRef device) noexcept;
    const Stream* streamOf(DeviceRef device) const noexcept;
    bool canKeep(const Stream* stream, const ScreenPut& write, bool picture) const noexcept;
    PutResult buildStream(const ViewerDescriptor& baseViewer, const QuickSettings& quickSettings,
                          DeviceRef device, uint32_t id, bool picture, bool sound,
                          Stream& out) const noexcept;

    bool soundPlays() const noexcept { return hostSound_ && !soundFailed_; }
    uint8_t soundChannels(const ViewerDescriptor& viewer) const noexcept;
    bool playsSound(const Move& move, const Place& sound) const noexcept;

    void makeCurrent(AppRef app, uint64_t nowUs, ScreenEffects& out) noexcept;
    void relocate(Move move, ScreenEffects& out) noexcept;
    EndReason reasonFor(DeviceRef device, const Move& move) const noexcept;
    void moveCast(const Move& move, ScreenEffects& out) noexcept;
    void adjustStream(Stream& stream, const Move& move, ScreenEffects& out) noexcept;
    static void endStream(Stream& stream, EndReason reason, ScreenEffects& out) noexcept;
    void recordEnded(DeviceRef device, EndReason reason, EndedWhat what) noexcept;
    void clearEnded(DeviceRef device) noexcept;
    void stopAll(EndReason reason, ScreenEffects& out, DeviceRef actor = 0) noexcept;
    ScreenEffects loseDevice(DeviceRef device, EndReason reason, bool castToo) noexcept;
    // The state changed from `before` to what it is now: settles what follows from
    // it, and moves the epoch if a view would show a difference.
    void settle(const State& before) noexcept;

    void handleAppExited(uint64_t nowUs, bool userClosed, ScreenEffects& out) noexcept;
    ScreenEpoch& epoch_;
    const uint64_t closeWaitUs_;
    OnGameExit onGameExit_ = OnGameExit::Stop;
    uint64_t exitGraceUs_ = 0;
    std::optional<AppRef> launcherApp_;
    bool exitGracePending_ = false;
    uint64_t exitGraceDeadlineUs_ = 0;
    HostScreen host_;
    bool hostSound_ = true;
    bool soundFailed_ = false; // until a write asks for the sound
    State state_;
    uint64_t startDeadlineUs_ = 0;
    std::array<uint64_t, MAX_APPS> closeDeadlinesUs_{}; // for an app that is closing
};

} // namespace satellite::screen
