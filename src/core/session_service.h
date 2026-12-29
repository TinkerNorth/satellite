// SPDX-License-Identifier: LGPL-3.0-or-later

// The ONLY place that mutates connection/controller state. All adapters call
// in; all platform concerns are behind the port interfaces.
//
// Sessions are declarative: PUT /api/connections upserts the full desired
// topology for a deviceId and this service converges the backend to it,
// returning the applied state. UDP never mutates topology (docs/contract.md).
#pragma once

#include "controller_activity.h"
#include "feedback_test.h"
#include "hot_table.h"
#include "mic_worker.h"
#include "pointer_worker.h"
#include "ports.h"
#include "screen/screen_epoch.h"
#include "tracked_mutex.h"
#include <cstdint>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <functional>

class SessionService {
  public:
    // Derives the per-session key from the pairing key + salt + token.
    // Injected so the core stays libsodium-free; production wires HKDF-SHA256
    // (net/session_crypto.h), tests may omit it (sessionKey = pairingKey).
    using KeyDeriver = std::function<void(const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                                          const uint8_t salt[SESSION_SALT_SIZE], uint32_t token,
                                          uint8_t outSessionKey[CRYPTO_KEY_SIZE])>;
    using KeyDeriverEx =
        std::function<void(const uint8_t pairingKey[CRYPTO_KEY_SIZE], const uint8_t* salt,
                           size_t saltLen, uint32_t token, uint8_t outSessionKey[CRYPTO_KEY_SIZE])>;
    void setKeyDeriverEx(KeyDeriverEx fn) { keyDeriverEx_ = std::move(fn); }

    // `audioCodecs` follows the same rule as `keyDeriver`: injected so the core
    // stays libopus-free (scripts/check_core_purity.sh), production wires
    // adapters/audio/opus_codec.h's factory, and it must outlive the service.
    // Null is a supported state, not a degraded one -- a build or a suite with
    // no codec still validates, gates and rate-limits audio, it just has
    // nowhere to put the samples.
    SessionService(IGamepadPort& backend, IClientPort& client, ILogPort& log,
                   KeyDeriver keyDeriver = {}, IAudioCodecFactory* audioCodecs = nullptr,
                   ProcessBarrierFn processBarrier = nullptr);
    ~SessionService();
    SessionService(const SessionService&) = delete;
    SessionService& operator=(const SessionService&) = delete;

    // The host's per-direction controller-audio gates, stored in a lock-free
    // atomic bitmask so Receive and AudioWorker read them in one atomic byte
    // load (zero std::function indirection). A plain function pointer source
    // (such as audioPolicyFromConfig) can also be wired once at startup and
    // synced into the atomic bitmask via notifyAudioPolicyChanged() / cold ticks.
    using AudioPolicyFn = ControllerAudioPolicy (*)();
    void setAudioPolicy(AudioPolicyFn fn) noexcept;
    void setAudioPolicy(ControllerAudioPolicy policy) noexcept;
    void notifyAudioPolicyChanged() noexcept;

    // Lock-free host mouse-control policy (read on receive and pointer threads
    // via a plain function pointer into ConfigStore's atomic flag).
    using MousePolicyFn = bool (*)();
    void setMousePolicy(MousePolicyFn fn);
    void setAllowMouseControl(bool allow);
    void notifyMousePolicyChanged();
    bool isMouseControlAllowed() const noexcept;

    // Protocol 7 opt-in keyboard control and clipboard sync policies.
    using BoolPolicyFn = bool (*)();
    void setKeyboardPolicy(BoolPolicyFn fn) noexcept;
    void setAllowKeyboardControl(bool allow) noexcept;
    bool isKeyboardControlAllowed() const noexcept;
    void setClipboardPolicy(BoolPolicyFn fn) noexcept;
    void setAllowClipboardSync(bool allow) noexcept;
    bool isClipboardSyncAllowed() const noexcept;

    // Protocol v8 per-stream input policy and active display binding for a
    // paired device's live session (mirrored into HotSlot for lock-free reads).
    void setSessionInputPolicy(const std::string& deviceId, bool interactive, bool gamepad,
                               uint32_t displayKey);

    using SessionModeCallback = std::function<void(uint32_t token, const SessionModeMessage&)>;
    using ClipboardCallback = std::function<void(uint32_t token, const ClipboardMessage&)>;
    void setSessionModeCallback(SessionModeCallback cb);
    void setClipboardCallback(ClipboardCallback cb);

    // Lock-free feedback hooks for an external virtual controller owner (such as
    // the opt-in GameStream host). All function pointers must be noexcept and
    // non-blocking; the pointed-to struct must outlive releaseExternalController().
    struct ExternalGamepadFeedback {
        void* user = nullptr;
        void (*onRumble)(void* user, uint32_t serial,
                         const RumbleReport& report) noexcept = nullptr;
        void (*onLightbar)(void* user, uint32_t serial, uint8_t r, uint8_t g,
                           uint8_t b) noexcept = nullptr;
        void (*onTriggerEffects)(void* user, uint32_t serial,
                                 const TriggerEffectsReport& report) noexcept = nullptr;
        void (*onPlayerLeds)(void* user, uint32_t serial, uint8_t ledMask) noexcept = nullptr;
    };

    IGamepadPort& gamepadBackend() noexcept { return backend_; }
    uint32_t allocateExternalController(GamepadIdentity identity,
                                        const ExternalGamepadFeedback* feedback);
    void releaseExternalController(uint32_t serial);

    // The screen half of the host: what it can show, whether it may, its epoch
    // and the way to say that moved. Wired once at startup, before any thread
    // reads it, like the audio policy. The two functions run under the state
    // lock, so they read atomics and nothing else. Left unset, no screen is
    // offered and every request for one is answered notSupported.
    struct ScreenHost {
        std::function<HostMediaSupport()> support;
        std::function<bool()> allowed;
        const satellite::screen::ScreenEpoch* epoch = nullptr;
        IScreenNoticePort* notices = nullptr;
        IScreenSessionsPort* sessions = nullptr;
    };
    void setScreenHost(const ScreenHost& host);
    HostMediaSupport hostMediaSupport() const;
    bool isScreenAllowed() const;
    // Whether this device has a session now that may see the screen.
    bool holdsScreenGrant(const std::string& deviceId) const {
        return screenGrantOf(deviceId) != 0;
    }
    // The number of the grant it holds, or 0; see EndedSession.
    uint64_t screenGrantOf(const std::string& deviceId) const;
    // What the host can or may show changed (the allowScreen switch, an encoder
    // that came or went): every session that asked for the screen is decided
    // again, and its epoch moves so its client reads the grant.
    void notifyScreenPolicyChanged();
    // The PC's screen epoch moved: SCREEN_STATE to every session that holds the
    // grant. Called after ScreenEpoch::move, never from the receive thread.
    void notifyScreenEpochMoved();

    // Lifecycle callbacks fired OUTSIDE SessionService's locks. Set once at
    // startup: `setActivePadsCallback` tracks total active virtual pads (drives
    // Windows dynamic timer resolution and event-driven tray status);
    // `setSessionWakeCallback` wakes the idle maintenance thread when a session
    // opens.
    using ActivePadsCallback = std::function<void(int activePads)>;
    using SessionWakeCallback = std::function<void()>;
    using BackendFailureCallback = std::function<void()>;
    void setActivePadsCallback(ActivePadsCallback cb);
    void setSessionWakeCallback(SessionWakeCallback cb);
    void setBackendFailureCallback(BackendFailureCallback cb);
    bool hasActiveSessions() const noexcept {
        return activeSessions_.load(std::memory_order_seq_cst) > 0;
    }

    // Declarative session upsert, keyed on deviceId. Creates the row on first
    // contact; afterwards rotates token/salt/sessionKey in place (connectionId
    // stays stable) and converges the controller set to `descriptors`. Missing
    // slots unplugged, new slots plugged, type-family changes transactionally
    // replugged. Per-controller failures ride in the result, never abort.
    SessionUpsertResult
    upsertSession(const std::string& deviceId, const std::string& deviceName,
                  const std::string& clientIP, const CryptoKey& pairingKey,
                  const std::vector<ControllerDescriptor>& descriptors, bool requestMouseControl,
                  int protocolVersion = PROTOCOL_VERSION, bool requestScreen = false,
                  bool requestKeyboardControl = false, bool requestClipboard = false);

    // Standalone single-controller upsert (PUT .../controllers/{idx}).
    // False when connectionId doesn't exist or isn't owned by deviceId.
    bool applyController(const std::string& connectionId, const std::string& deviceId,
                         const ControllerDescriptor& desc, ControllerApplyResult& outResult,
                         uint16_t& outEpoch);

    // Removes the SLOT only; the session lives on (zero-controller sessions are
    // valid). Idempotent. False when connectionId doesn't exist or isn't owned
    // by deviceId.
    bool removeController(const std::string& connectionId, const std::string& deviceId,
                          uint8_t ctrlIdx, uint16_t& outEpoch);

    // Applied state for the reconcile endpoint (GET /api/connections/{id}),
    // scoped to the owning device. `deviceId` empty: admin scope (any owner).
    struct SessionView {
        bool found = false;
        std::string connectionId;
        std::string deviceId;
        uint16_t epoch = 0;
        bool mouseControlGranted = false;
        std::string mouseControlDenyReason;
        bool keyboardControlRequested = false;
        bool keyboardControlGranted = false;
        std::string keyboardControlDenyReason;
        bool clipboardRequested = false;
        bool clipboardGranted = false;
        std::string clipboardDenyReason;
        bool screenRequested = false;
        ScreenGrant screen;
        int protocolVersion = PROTOCOL_VERSION;
        struct CtrlView {
            uint8_t ctrlIdx;
            uint8_t appliedType;
            uint16_t caps;
            uint8_t touchpadMode;
            bool motionSinkSupportedForType;
            bool motionBackendOk;
            std::string backendId;
            std::string preferredBackend;
        };
        std::vector<CtrlView> controllers;
    };
    SessionView getSessionView(const std::string& connectionId, const std::string& deviceId) const;

    // Close by connectionId. `reason` is broadcast via close-notify 0x000F
    // BEFORE teardown when `notify`; a client closing its own session passes
    // notify=false. Returns controllers removed, -1 when not found (or owned by
    // another device when deviceId non-empty).
    int closeSessionById(const std::string& connectionId, const std::string& deviceId,
                         uint8_t reason, bool notify);

    // Close any live session for a device (unpair path). Returns sessions closed.
    int closeSessionsForDevice(const std::string& deviceId, uint8_t reason);

    // Close all connections (receiver stop / app shutdown). Broadcasts the
    // close-notify (reason, default shutdown) before teardown.
    void closeAllSessions(uint8_t reason = CLOSE_REASON_SHUTDOWN);

    // Packet handling (called by UDP adapter).

    // True if the report was submitted successfully.
    bool handleGamepadData(uint32_t token, uint8_t ctrlIdx, const InputReport& input);

    // Sends the enriched heartbeat ACK (status + epoch + bitmap).
    void handleHeartbeat(uint32_t token);
    // The protocol 6 form, carrying the screen epoch the client last read (0
    // before its first read): the same ACK, then SCREEN_STATE when the session
    // holds the screen grant and the PC is at another epoch.
    void handleHeartbeat(uint32_t token, uint32_t clientScreenEpoch);

    // Rumble fired by the backend's notification thread. Resolves serial to
    // controller, records the game's HID motor bytes, then forwards the
    // per-motor MAX of those and any live haptic reduction (see
    // handleHapticAudioFromBackend), coalescing against the last forwarded
    // state so only unique updates leave. `wireDurationMs` stamps a duration
    // the dish can't invent (Linux uinput "play" events have none); the
    // RUMBLE_WIRE_DURATION_MS default matches the dish-side rumble heartbeat
    // that refreshes the actuator.
    void handleRumbleFromBackend(uint32_t serial, const RumbleReport& report,
                                 uint16_t wireDurationMs = RUMBLE_WIRE_DURATION_MS);

    // IMU sample (MSG_MOTION). Caches for the web UI and forwards via
    // submitMotion when active. Returns whether the backend accepted it. False
    // is NOT an error; senders keep streaming.
    bool handleMotionData(uint32_t token, uint8_t ctrlIdx, const MotionReport& report);

    // Battery update (MSG_BATTERY). Caches the value and forwards via
    // submitBattery on platforms with a battery channel. Returns true if
    // (token, ctrlIdx) resolved to an active controller.
    bool handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx, const BatteryReport& report);

    // Touchpad sample (MSG_TOUCHPAD). Always caches, then routes per the
    // controller's touchpadMode: DS4 to submitTouchpad, MOUSE to finger-0 delta
    // then submitRelativeMouse (gated on the mouseControl grant), OFF to cache
    // only. Returns whether the routed sink accepted it. False is NOT an error.
    bool handleTouchpadData(uint32_t token, uint8_t ctrlIdx, const TouchpadReport& report);

    // Protocol v5/v7 session-scoped pointer sample (MSG_POINTER, 0x0016).
    bool handlePointerData(uint32_t token, const TouchpadReport& report);

    // Protocol 7 input & desktop control opcodes (0x0019..0x0020).
    bool handleKeyboardData(uint32_t token, const KeyboardReport& report);
    bool handleTextData(uint32_t token, const TextReport& report);
    bool handlePointerAbsData(uint32_t token, const PointerAbsReport& report);
    bool handlePointerRelData(uint32_t token, const PointerRelReport& report);
    bool handleTouchData(uint32_t token, const TouchReport& report);
    bool handlePenData(uint32_t token, const PenReport& report);
    bool handleClipboardData(uint32_t token, const ClipboardMessage& msg);
    bool handleSessionModeData(uint32_t token, const SessionModeMessage& msg);

    // Lightbar change from the backend's dedicated callback. Resolves serial to
    // controller, coalesces, sends only unique updates.
    void handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g, uint8_t b);

    // Trigger-effect blocks from the backend's raw-output callback. Coalesces,
    // then forwards only to senders that advertised CAP_TRIGGER_EFFECTS.
    void handleTriggerEffectsFromBackend(uint32_t serial, const TriggerEffectsReport& report);

    // Player-LED bitmask from the backend's raw-output callback. Coalesces,
    // then forwards only to senders that advertised CAP_PLAYER_LEDS.
    void handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask);

    // One MSG_MIC_AUDIO frame: the sender's microphone, headed for the emulated
    // pad's mic endpoint. `opus` is one whole 20 ms packet, valid only for this
    // call. Validates session, slot and CAP_MIC, then rate-limits, then hands
    // the packet to the decode path; returns true only when it got that far.
    // Every rejection is a SILENT drop on the wire (the stream is best-effort
    // and there is no error channel for it), logged once per session per cause.
    bool handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq, const uint8_t* opus,
                        size_t opusLen);

    // Speaker PCM from the backend's audio callback: what a game wrote to the
    // pad's speaker/headset endpoint. `frames` per-channel, interleaved stereo,
    // valid only for this call. Resolves serial to controller, gates on
    // CAP_SPEAKER, then hands the frame to the encode path.
    bool handleSpeakerAudioFromBackend(uint32_t serial, const int16_t* stereo48k, size_t frames);

    // Haptic PCM from the backend's audio callback: what a game wrote to the
    // pad's two actuator lanes. Same framing as the speaker. A sender that
    // advertised CAP_HAPTIC_AUDIO gets the waveform as MSG_HAPTIC_AUDIO; one
    // that advertised only CAP_RUMBLE gets each window reduced to motor
    // strength and mixed into the MSG_RUMBLE path (core/audio/haptic_envelope.h);
    // one that advertised neither gets nothing.
    bool handleHapticAudioFromBackend(uint32_t serial, const int16_t* stereo48k, size_t frames);

    // Mic-mute LED state (MIC_LED_STATE_*) from the backend's raw-output
    // callback. Coalesces, then forwards only to senders that advertised
    // CAP_MIC: a mute lamp with no microphone behind it has nothing to report.
    void handleMicLedFromBackend(uint32_t serial, uint8_t state);

    // The dashboard's Test button: each requested lane the controller's
    // descriptor claimed goes out once as its existing message; the rest are
    // skipped. Admin scope. False when the connection or an active controller
    // at ctrlIdx is not there. Leaves the game's cached feedback state alone.
    bool testController(const std::string& connectionId, uint8_t ctrlIdx,
                        const std::vector<satellite::FeedbackLane>& lanes,
                        satellite::FeedbackTestPlan& outPlan);

    // Look up a connection's key + last counter; false if token not found.
    // outSeenCounter, when given, reports whether any counter has been accepted
    // yet: until then lastCounter carries no replay information. outSlot, when
    // given, returns the HotTable slot index so the caller can pass it back to
    // handleGamepadDataAndUpdate / updatePostDecryptV4 without scanning twice.
    bool getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                        bool* outSeenCounter = nullptr, int* outSlot = nullptr) const;

    void updatePostDecrypt(uint32_t token, uint32_t counter, const std::string& clientIP,
                           uint16_t clientPort);

    // Hot-path variant: IPv4 in network byte order, skipping the per-packet
    // string allocation. Optional slotHint/now avoid a duplicate HotTable scan
    // and steady_clock read when the caller already did both.
    void updatePostDecryptV4(uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder,
                             uint16_t clientPort, int slotHint = -1,
                             std::chrono::steady_clock::time_point now = {});

    // FUSED hot path: updatePostDecryptV4 + handleGamepadData. True if the
    // report was submitted successfully.
    bool handleGamepadDataAndUpdate(uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder,
                                    uint16_t clientPort, uint8_t ctrlIdx, const InputReport& input,
                                    int slotHint = -1,
                                    std::chrono::steady_clock::time_point now = {});

    // Thread-safe snapshot of all connections for JSON serialization.
    struct ConnectionSnapshot {
        std::string connectionId;
        uint32_t token;
        std::string deviceId;
        std::string deviceName;
        std::string clientIP;
        int64_t connectedAtEpoch; // steady-clock seconds (boot-relative)
        uint16_t epoch;
        int activeControllerCount;
        bool mouseControlGranted;
        bool screenGranted;
        int protocolVersion;
        // Always Active or NotResponding here (an existing connection is at
        // least Active). The full enum is surfaced by /api/devices.
        DeviceLinkState linkState;
        struct CtrlInfo {
            uint8_t index;
            uint32_t serial;
            bool active;
            // Adapter truth, not inferred from serial > 0.
            bool pluggedIn;
            // What the host's user has disabled of the virtual device: with
            // every input presentation disabled the backend writes nothing to
            // it, and the slot is kept for when one is enabled.
            HostDisabled hostDisabled;
            uint8_t controllerType;
            uint8_t touchpadMode;
            // level/status unspecified until batteryKnown.
            bool batteryKnown;
            uint8_t batteryLevel;  // 0..100, or BATTERY_LEVEL_UNKNOWN
            uint8_t batteryStatus; // BATTERY_STATUS_*
            // motionCapable: CAP_MOTION advertised. motionActive: a MSG_MOTION
            // decoded. motionSink: motion also reaching the IMU surface (false =
            // cached only: Xbox, old ViGEmBus, or macOS).
            bool motionCapable;
            bool motionActive;
            bool motionSink;
            // Backend has an IMU surface for the chosen type. Lets the UI warn
            // that an Xbox-typed slot can never sink motion.
            bool motionSinkSupportedForType;
            // Per-serial IMU sink created at plug-in. False distinguishes "kernel
            // rejected the motion node" from "no game subscribed yet". Meaningful
            // on Linux; true elsewhere.
            bool motionBackendOk;
            std::string backendId;
            bool touchpadActive;
            // lightbarCapable: the CAP_LIGHTBAR bit and the gate for emitting
            // MSG_LIGHTBAR. lightbarKnown once a colour is set; r/g/b hold the
            // latest (0,0,0 until known).
            bool lightbarCapable;
            bool lightbarKnown;
            uint8_t lightbarR;
            uint8_t lightbarG;
            uint8_t lightbarB;
            MotionReport motion;
            TouchpadReport touchpad;
            // The CAP_* word the client's descriptor claimed.
            uint16_t caps;
            GameOutputKind lastGameOutput;
            int64_t lastGameOutputAtMs;
            uint8_t requestedType;
            // The backend presented the persona that carries the pad's audio
            // function (HIDMaestro's composite).
            bool composite;
            int64_t pluggedAtMs;
            satellite::InputFacts input;
            GameOutputRecord output;
        };
        std::vector<CtrlInfo> controllers;
    };
    struct ConnectionsSnapshot {
        std::vector<ConnectionSnapshot> connections;
        int totalControllers;
        int maxControllers;
        bool backendAvailable;
    };
    ConnectionsSnapshot getConnectionsSnapshot() const;

    AudioStreamCounts audioCounts() const;
    PointerCounts pointerCounts() const;

    int activeSessionCount() const;
    // Whole seconds since this service was built, which is process start.
    int64_t uptimeSeconds() const;

    bool isDeviceConnected(const std::string& deviceId) const;

    // Per-paired-device link state (server's view): Paired when no live
    // connection, NotResponding when the live connection's last packet is past
    // the stalling threshold but not yet reaped, else Active. Linking is never
    // returned: the PUT handshake is synchronous, so the connection is either
    // absent (Paired) or present (Active).
    DeviceLinkState linkStateForDevice(const std::string& deviceId) const;

    // Remove timed-out connections (the REST-open grace window is honoured).
    // Returns number reaped.
    int reapTimedOut();

    // The motor-state tick (RUMBLE_REFRESH_MS cadence, from the maintenance
    // thread): re-sends a held HID level before the client's duration runs
    // out, and sends the stop for a haptic reduction whose stream ended
    // without a silent window. Returns the number of rumble packets sent. The
    // same pass gives back the state a Test burst held once its hold ends.
    int refreshRumble();

    // Once a second, from the maintenance thread: each active pad's input
    // count becomes its rate and last arrival. `nowMs` is Unix milliseconds.
    void sampleInputActivity(int64_t nowMs);

    // The same tick's other half: lets the backend keep an idle pad
    // reporting (IGamepadPort::refreshIdleInput).
    void refreshIdleInput();

    // The same tick: IGamepadPort::recheckDrivers, then a topology change for
    // the pads whose virtual device the backend lost (IGamepadPort::
    // lostSerials): each is unplugged and its slot vacated, so its client's
    // reconcile loop plugs it again. Like the reaper it takes the topology lock
    // with try_lock, and a tick that finds it held leaves them to the next.
    void recheckDrivers();

    // True while the virtual-pad bus is open (false when closed idle with 0
    // active controllers; not a driver-installation probe).
    bool isBackendAvailable() const;
    int totalActiveControllers() const;
    int availableSlots() const;

#ifdef SATELLITE_BUILD_TESTS
    // Test seam: shift a connection's liveness clocks backwards so the
    // reap/grace/stall paths are testable without real sleeps.
    void backdateForTest(uint32_t token, int lastPacketSecondsAgo, int graceSecondsAgo);
    // Test seam: reopen a controller's mic allowance so a suite can stream past
    // MIC_AUDIO_MAX_PACKETS_PER_SEC frames without spending real seconds. Any
    // audio test longer than 75 frames needs this or it measures the rate
    // limiter instead of the thing under test.
    void resetMicRateWindowForTest(uint32_t token, uint8_t ctrlIdx);
    // Test seam: preset the outbound speaker sequence, so the u16 wrap is
    // reachable without encoding 65536 frames of audio to get there.
    void setSpeakerSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq);
    void setHapticSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq);
    void backdatePointerRefusalLogForTest(uint32_t token, int secondsAgo);
    void backdatePointerRefusalNotifyForTest(uint32_t token, int secondsAgo);
    // Test seam: end a Test burst's hold now, so the give-back is reachable
    // without waiting TEST_HOLD_MS.
    void endFeedbackTestHoldForTest(uint32_t token, uint8_t ctrlIdx);
    void bindReceiveThreadForTest();
    uint64_t foreignRxWritesForTest() const;
    struct HeartbeatAckView {
        bool found = false;
        bool backendAvailable = false;
        uint8_t totalActiveControllers = 0;
        uint16_t epoch = 0;
        uint16_t activeBitmap = 0;
    };
    HeartbeatAckView coldHeartbeatAckForTest(uint32_t token) const;
    bool drainPointerForTest();
    std::thread::id pointerThreadForTest() const;
    bool drainMicForTest();
    std::thread::id micThreadForTest() const;
#endif

  private:
    // getConnectionsSnapshot's steps, one connection and one controller at a
    // time, under the lock the caller holds.
    ConnectionSnapshot::CtrlInfo snapshotController(const Connection& conn,
                                                    const Controller& ctrl) const;
    ConnectionSnapshot snapshotConnection(uint32_t token, const Connection& conn,
                                          std::chrono::steady_clock::time_point now) const;
    static DeviceLinkState linkStateAt(const Connection& conn,
                                       std::chrono::steady_clock::time_point now);
    IGamepadPort& backend_;
    IClientPort& client_;
    ILogPort& log_;
    KeyDeriver keyDeriver_;
    KeyDeriverEx keyDeriverEx_;
    // Non-owning; null when this build has no codec (see the constructor).
    IAudioCodecFactory* audioCodecs_ = nullptr;
    static constexpr uint8_t AUDIO_POLICY_MIC_BIT = 0x01U;
    static constexpr uint8_t AUDIO_POLICY_SPEAKER_BIT = 0x02U;
    static constexpr uint8_t AUDIO_POLICY_HAPTICS_BIT = 0x04U;
    static constexpr uint8_t AUDIO_POLICY_ALL_BITS =
        static_cast<uint8_t>(static_cast<unsigned>(AUDIO_POLICY_MIC_BIT) |
                             static_cast<unsigned>(AUDIO_POLICY_SPEAKER_BIT) |
                             static_cast<unsigned>(AUDIO_POLICY_HAPTICS_BIT));
    std::atomic<uint8_t> audioPolicyBits_{AUDIO_POLICY_ALL_BITS};
    std::atomic<AudioPolicyFn> audioPolicySource_{nullptr};
    ControllerAudioPolicy audioPolicy() const noexcept;
    std::atomic<bool> allowMouseControl_{true};
    std::atomic<MousePolicyFn> mousePolicy_{nullptr};
    std::atomic<bool> lastMouseAllowed_{true};
    std::atomic<bool> allowKeyboardControl_{false};
    std::atomic<BoolPolicyFn> keyboardPolicy_{nullptr};
    std::atomic<bool> allowClipboardSync_{false};
    std::atomic<BoolPolicyFn> clipboardPolicy_{nullptr};
    SessionModeCallback sessionModeCb_;
    ClipboardCallback clipboardCb_;
    struct RxKeyboardState {
        uint32_t keyEpoch = 0;
        bool seenSeq = false;
        uint16_t maxSeq = 0;
        uint64_t seqMask = 0;
        bool seenTextSeq = false;
        uint16_t maxTextSeq = 0;
        bool seenAbsScrollSeq = false;
        uint16_t maxAbsScrollSeq = 0;
    };
    std::array<RxKeyboardState, MAX_SESSIONS> rxKeyboard_{};
    ScreenHost screenHost_;
    // The switch as the sessions were last decided by it. Guarded by mtx_.
    bool lastScreenAllowed_ = false;
    HostMediaSupport lastScreenSupport_;
    void tellSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) const;
    // For these devices, less the ones that still have a session with the grant.
    std::vector<EndedSession> endedSessionsLocked(const std::vector<std::string>& deviceIds) const;
    uint64_t screenGrantOfLocked(const std::string& deviceId) const;
    void answerHeartbeat(uint32_t token, const uint32_t* clientScreenEpoch);

    struct AudioCounters {
        std::atomic<uint64_t> micDropped{0};
        std::atomic<uint64_t> speakerSent{0};
        std::atomic<uint64_t> speakerSilenceSuppressed{0};
        std::atomic<uint64_t> speakerEncodeFailed{0};
        std::atomic<uint64_t> hapticSent{0};
        std::atomic<uint64_t> hapticSilenceSuppressed{0};
        std::atomic<uint64_t> hapticEncodeFailed{0};
        std::atomic<uint64_t> hapticReducedToRumble{0};
    };
    AudioCounters audio_;
    static void bumpAudio(std::atomic<uint64_t>& c) { c.fetch_add(1, std::memory_order_relaxed); }

    HotTable hot_;
    RxEpoch rx_;
    bool submitHotFrame(uint32_t token, uint8_t ctrlIdx, const InputReport& input, bool record,
                        uint32_t counter, uint64_t clientAddr, int slotHint = -1,
                        std::chrono::steady_clock::time_point now = {});
    void recordHotDatagram(uint32_t token, uint32_t counter, uint64_t clientAddr, int slotHint = -1,
                           std::chrono::steady_clock::time_point now = {});

    struct PadRead {
        int slot = -1;
        uint32_t keyEpoch = 0;
        uint32_t session = 0;
        bool active = false;
        uint32_t serial = 0;
        uint32_t info = 0;
        uint32_t gen = 0;
        uint32_t stamp = 0;
        uint32_t row = 0;
    };
    bool readPad(uint32_t token, uint8_t ctrlIdx, PadRead& out) const;
    RxPad& rxPadFor(const PadRead& pad);
    void noteRxWrite();
    bool sessionName(int slot, uint32_t keyEpoch, std::string& out) const;
    bool dropMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint8_t cause);
    bool handOverMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint16_t seq, const uint8_t* opus,
                          size_t opusLen);
    std::array<RxPad, MAX_BACKEND_CONTROLLERS + 1> rxPads_{};
    // Per serial, the input frames handed to the backend. The receive thread
    // is the only writer; indexed by the hot word's masked serial, so the
    // frame path needs no bound check. The cold side reads it to count from a
    // pad's plug.
    std::array<std::atomic<uint64_t>, HOT_CTRL_SERIAL_MASK + 1> inputFrames_{};
    std::array<RxSession, MAX_SESSIONS> rxSessions_{};
    std::atomic<int> activePads_{0};
    std::atomic<int> activeSessions_{0};
    TrackedMutex notifyMtx_{"service.notify"};
    int lastNotifiedActivePads_ = 0;
    ActivePadsCallback activePadsCb_;
    SessionWakeCallback sessionWakeCb_;
    BackendFailureCallback backendFailureCb_;
    struct PendingClipboardEvent {
        uint32_t token = 0;
        ClipboardMessage msg{};
    };
    struct PendingSessionModeEvent {
        uint32_t token = 0;
        SessionModeMessage msg{};
    };
    using ClipboardQueue = satellite::MpscQueue<PendingClipboardEvent, 32>;
    std::unique_ptr<ClipboardQueue> pendingClipboard_{std::make_unique<ClipboardQueue>()};
    satellite::MpscQueue<PendingSessionModeEvent, 32> pendingSessionMode_;
    void drainDeferredCallbacks();
    void notifyActivePads();
    void notifySessionWake();
    void notifyBackendFailure();
    std::array<std::atomic<uint32_t>, MAX_BACKEND_CONTROLLERS + 1> hidMotors_{};
    // Per-serial lock-free rumble/haptic mixing & TX serialization mailbox.
    // - hapticPacked packs [31:0] = motors (strong|weak<<16) and [63:32] = expiresRelMs
    //   (0 = inactive/expired) in a single 64-bit atomic (zero torn reads).
    // - lastSentPacked packs [31:0] = motors and [63:32] = expiresRelMs
    //   (0 = unsent, 0xFFFFFFFF = infinite durationMs == 0).
    // - txState serializes TX emission across AudioWorker and BackendWorker/Maintenance
    //   via wait-free try-claim + drain (zero locks, zero spinning, causal TX order).
    struct alignas(64) RumbleHotState {
        std::atomic<uint32_t> gen{0};
        std::atomic<uint32_t> hidLevel{0};
        std::atomic<uint64_t> hapticPacked{0};
        std::atomic<uint64_t> lastSentPacked{0};
        std::atomic<uint32_t> hapticSentMs{0};
        std::atomic<uint32_t> lastSentMs{0};
        std::atomic<uint32_t> txState{0};
        std::array<uint8_t, 64U - (5U * sizeof(std::atomic<uint32_t>)) -
                                (2U * sizeof(std::atomic<uint64_t>))>
            pad_{};
    };
    static_assert(sizeof(RumbleHotState) == 64U);
    struct FeedbackHotState {
        std::atomic<uint32_t> gen{0};
        std::atomic<uint8_t> testHeldLanes{0};
        std::atomic<uint8_t> lastGameOutput{0};
        std::atomic<uint16_t> playerLedsPacked{0}; // bit8=valid, [7:0]=mask
        std::atomic<uint16_t> micLedPacked{0};     // bit8=valid, [7:0]=state
        std::atomic<uint32_t> lightbarPacked{0};   // bit24=valid, [23:16]=r, [15:8]=g, [7:0]=b
        std::atomic<uint32_t> rumbleMotors{0};
        std::atomic<uint64_t> rumbleCount{0};
        std::atomic<int64_t> rumbleAtMs{0};
        std::atomic<uint64_t> lightbarCount{0};
        std::atomic<int64_t> lightbarAtMs{0};
        std::atomic<uint64_t> triggerCount{0};
        std::atomic<int64_t> triggerAtMs{0};
        std::atomic<uint64_t> playerLedsCount{0};
        std::atomic<int64_t> playerLedsAtMs{0};
        std::atomic<uint64_t> micLedCount{0};
        std::atomic<int64_t> micLedAtMs{0};
        std::atomic<int64_t> lastGameOutputAtMs{0};
        std::atomic<uint32_t> triggerSeq{0};
        bool triggerValid = false;
        TriggerEffectsReport triggers{};

        void reset(uint32_t newGen) noexcept {
            testHeldLanes.store(0, std::memory_order_relaxed);
            lastGameOutput.store(0, std::memory_order_relaxed);
            playerLedsPacked.store(0, std::memory_order_relaxed);
            micLedPacked.store(0, std::memory_order_relaxed);
            lightbarPacked.store(0, std::memory_order_relaxed);
            rumbleMotors.store(0, std::memory_order_relaxed);
            rumbleCount.store(0, std::memory_order_relaxed);
            rumbleAtMs.store(0, std::memory_order_relaxed);
            lightbarCount.store(0, std::memory_order_relaxed);
            lightbarAtMs.store(0, std::memory_order_relaxed);
            triggerCount.store(0, std::memory_order_relaxed);
            triggerAtMs.store(0, std::memory_order_relaxed);
            playerLedsCount.store(0, std::memory_order_relaxed);
            playerLedsAtMs.store(0, std::memory_order_relaxed);
            micLedCount.store(0, std::memory_order_relaxed);
            micLedAtMs.store(0, std::memory_order_relaxed);
            lastGameOutputAtMs.store(0, std::memory_order_relaxed);
            uint32_t seq = triggerSeq.load(std::memory_order_relaxed);
            if ((seq & 1U) != 0U) seq++;
            triggerSeq.store(seq + 1U, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            triggerValid = false;
            triggers = TriggerEffectsReport{};
            triggerSeq.store(seq + 2U, std::memory_order_release);
            gen.store(newGen, std::memory_order_release);
        }

        bool updateTriggers(const TriggerEffectsReport& report) noexcept {
            uint32_t seq = triggerSeq.load(std::memory_order_acquire);
            for (;;) {
                if ((seq & 1U) != 0U) {
                    std::this_thread::yield();
                    seq = triggerSeq.load(std::memory_order_acquire);
                    continue;
                }
                if (triggerSeq.compare_exchange_weak(seq, seq + 1U, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
                    break;
                }
            }
            const bool unchanged = triggerValid && triggers == report;
            if (!unchanged) {
                triggers = report;
                triggerValid = true;
            }
            triggerSeq.store(seq + 2U, std::memory_order_release);
            return !unchanged;
        }

        bool readTriggers(TriggerEffectsReport& out, bool& outValid) const noexcept {
            for (int attempt = 0; attempt < 32; attempt++) {
                const uint32_t before = triggerSeq.load(std::memory_order_acquire);
                if ((before & 1U) != 0U) {
                    std::this_thread::yield();
                    continue;
                }
                outValid = triggerValid;
                out = triggers;
                std::atomic_thread_fence(std::memory_order_acquire);
                if (triggerSeq.load(std::memory_order_relaxed) == before) return true;
            }
            return false;
        }
    };
    std::array<FeedbackHotState, MAX_BACKEND_CONTROLLERS + 1> feedbackHot_{};
    std::array<RumbleHotState, MAX_BACKEND_CONTROLLERS + 1> rumbleHot_{};
    std::array<std::atomic<const ExternalGamepadFeedback*>, MAX_BACKEND_CONTROLLERS + 1>
        externalFeedback_{};
    std::array<std::atomic<uint32_t>, MAX_BACKEND_CONTROLLERS + 1> externalFeedbackInFlight_{};
    bool externalSerial_[MAX_BACKEND_CONTROLLERS] = {};
    int externalActiveControllers_ = 0;
    uint32_t hotMs(std::chrono::steady_clock::time_point now) const noexcept;
    template <typename EmitFn>
    bool drainRumbleTx(RumbleHotState& st, uint32_t gen, bool fromHid, uint16_t requestedDurationMs,
                       bool force, EmitFn&& emit);
#ifdef SATELLITE_BUILD_TESTS
    std::atomic<std::thread::id> rxOwnerForTest_{};
    std::atomic<uint64_t> foreignRxWrites_{0};
#endif
    PointerWorker pointer_{backend_, log_,     hot_,
                           &rx_,     &client_, [this] { return isMouseControlAllowed(); }};
    MicWorker mic_{backend_, log_, hot_, rx_, audioCodecs_};

    TrackedMutex topoMtx_{"service.topology"};
    mutable TrackedMutex mtx_{"service.state"}; // protects connections_, serial state, scan cursor
    std::unordered_map<uint32_t, Connection> connections_;
    bool serialInUse_[MAX_BACKEND_CONTROLLERS] = {};
    // A serial whose unplug could not be confirmed is quarantined (never
    // reallocated) until the backend bus closes; a zombie target on it would
    // poison the next plug. Cleared whenever the bus is (re)opened from idle.
    bool serialQuarantined_[MAX_BACKEND_CONTROLLERS] = {};
    // Whose unconfirmed unplug each quarantine is: only that backend's word
    // that it has since been seen through ends it.
    std::string serialQuarantinedBy_[MAX_BACKEND_CONTROLLERS];
    // Round-robin scan start so a just-freed serial isn't reused while its PnP
    // removal may still be in flight.
    uint32_t serialScanStart_ = 0;
    uint32_t nextPlugGen_ = 0;
    const std::chrono::steady_clock::time_point startedAt_ = std::chrono::steady_clock::now();
    uint32_t nextRow_ = 0;
    uint32_t nextPointerStamp_ = 0;

    struct PadChange {
        enum class Kind : uint8_t { Refuse, Update, Add, Replug, ReplugInPlace, Remove };
        Kind kind = Kind::Refuse;
        ControllerDescriptor desc;
        uint8_t result = APPLY_OK;
        uint8_t appliedType = CONTROLLER_TYPE_XBOX;
        uint32_t serial = 0;
        uint32_t retiring = 0;
        bool waits = false;
        bool busDown = false;
        bool plugged = false;
        bool addedMicCap = false;
        bool addedSpeakerCap = false;
        bool addedHapticCap = false;
    };
    struct RetiredSerial {
        uint32_t serial = 0;
        bool unplugged = false;
        // The backend that owned the serial when it was retired, before the
        // unplug lets it go.
        std::string backend;
    };
    struct TopologyChange {
        std::vector<PadChange> pads;
        std::vector<RetiredSerial> retired;
        bool busReopened = false;
    };
    struct SessionMint {
        Connection row;
        uint32_t token = 0;
        uint8_t salt[SESSION_SALT_SIZE_V7] = {};
        size_t saltLen = SESSION_SALT_SIZE;
        uint8_t key[CRYPTO_KEY_SIZE] = {};
    };
    static std::vector<ControllerDescriptor>
    dedupDescriptors(const std::vector<ControllerDescriptor>& descriptors);
    static PadChange planRemoval(uint8_t ctrlIdx);
    static void deferUnservedAdds(TopologyChange& change);
    static bool plugsInRound(const PadChange& pad, bool secondRound);
    void plugPads(TopologyChange& change, bool secondRound);
    void convergePads(Connection& conn, TopologyChange& change);
    void settlePadChange(Connection& conn, TopologyChange& change);
    void unplugRetired(std::vector<RetiredSerial>& retired);
    void finishTeardown(std::vector<RetiredSerial>& retired);
    void closeBusIfIdle(bool idle);

    // Controller audio. Every half runs past every gate handleMicAudio /
    // handleSpeakerAudioFromBackend / handleHapticAudioFromBackend applies, so
    // they only ever see frames that belong to a bound, capable slot.
    // The two outbound lanes share one shape (stereo, 20 ms, own seq) and one
    // code path; this picks the encoder, the counters and the wire message.
    enum class OutboundAudioLane : uint8_t { Speaker, Haptic };
    static constexpr size_t AUDIO_LANE_FRAME_SAMPLES =
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS;
    struct AudioLane {
        uint32_t gen = 0;
        std::unique_ptr<IAudioEncoder> encoder;
        std::array<int16_t, AUDIO_LANE_FRAME_SAMPLES> pending{};
        size_t pendingCount = 0;
        uint16_t seq = 0;
    };
    struct AudioTarget {
        uint32_t gen = 0;
        uint16_t caps = 0;
    };
    enum class EndpointRead : uint8_t { Bound, Unbound, Changing };
    AudioLane& audioLane(OutboundAudioLane lane, uint32_t serial, uint32_t gen);
    bool readAudioTarget(uint32_t serial, AudioTarget& out) const;
    EndpointRead readAudioEndpoint(uint32_t serial, uint32_t gen, SessionEndpoint& to,
                                   uint8_t& ctrlIdx);
    bool encodeAndSendAudio(OutboundAudioLane lane, uint32_t serial, const AudioTarget& target,
                            const int16_t* stereo48k, size_t frames);
    void sendAudioWindow(OutboundAudioLane lane, uint32_t serial, AudioLane& state,
                         const int16_t* frame);
    void reduceHapticWindow(uint32_t serial, uint32_t gen, const int16_t* frame);
    std::array<AudioLane, MAX_BACKEND_CONTROLLERS + 1> speakerLanes_{};
    std::array<AudioLane, MAX_BACKEND_CONTROLLERS + 1> hapticLanes_{};
    // Cold-staged Opus encoders pre-allocated on Topology plug/update so
    // AudioWorker never heap-allocates an Opus encoder on the first packet.
    std::array<std::atomic<IAudioEncoder*>, MAX_BACKEND_CONTROLLERS + 1> stagedSpeakerEnc_{};
    std::array<std::atomic<IAudioEncoder*>, MAX_BACKEND_CONTROLLERS + 1> stagedHapticEnc_{};
    void stageAudioCodecsForSerial(uint32_t serial, bool mic, bool speaker, bool haptic);
    void clearStagedAudioCodecsForSerial(uint32_t serial) noexcept;

    // Helpers below assume the caller holds mtx_.
    // Backend serial to its owning connection + ACTIVE controller; false when
    // nothing holds it (a stray event from a just-unplugged controller's
    // worker).
    bool findBySerialLocked(uint32_t serial, Connection*& outConn, Controller*& outCtrl);
    // The one place MSG_RUMBLE leaves from: per-motor MAX of the HID motors and
    // the (unexpired) haptic reduction, coalesced against the last send.
    // `force` re-sends an unchanged level, which the haptic path needs to keep
    // a steady level alive past the client's duration timer. True when a
    // packet left. Serialized under mtx_ against stop-rumble and slot teardown.
    bool forwardRumbleLocked(Connection& conn, Controller& ctrl, uint16_t wireDurationMs,
                             bool force);
    void seedRumbleLocked(Controller& ctrl);
    void sendSeededRumbleLocked(Connection& conn);
    // Every feedback state a session's pads hold (light bar, trigger effects,
    // player LEDs) that their caps admit, sent again once its client can first
    // be reached. Never the mic lamp, rumble or audio (see the definition).
    void resendFeedbackStateLocked(const Connection& conn);
    void resendControllerFeedbackStateLocked(const Connection& conn, const Controller& ctrl);
    // The time it recorded, Unix milliseconds.
    int64_t noteGameOutputLocked(Controller& ctrl, GameOutputKind kind);
    uint64_t inputCountFor(const Controller& ctrl) const;
    void giveBackTestLaneLocked(const Connection& conn, const Controller& ctrl,
                                satellite::FeedbackLane lane);
    void giveBackTestHoldLocked(const Connection& conn, Controller& ctrl);
    void sendTestLaneLocked(const Connection& conn, const Controller& ctrl,
                            satellite::FeedbackLane lane);
    Connection* findByDeviceId(const std::string& deviceId);
    Connection* findByConnectionId(const std::string& connectionId);
    const Connection* findByConnectionId(const std::string& connectionId) const;
    bool reserveSessionLocked(const std::string& deviceId, const std::string& deviceName,
                              SessionMint& mint);
    void mintSessionKeyLocked(const uint8_t pairingKey[CRYPTO_KEY_SIZE], SessionMint& mint);
    Connection& adoptSessionLocked(Connection* existing, const std::string& deviceName,
                                   SessionMint& mint);
    void planSessionPadsLocked(const Connection& conn,
                               const std::vector<ControllerDescriptor>& desired,
                               TopologyChange& change);
    void planPadLocked(const Connection& conn, const ControllerDescriptor& desc, PadChange& pad);
    void commitPadsLocked(Connection& conn, TopologyChange& change, bool secondRound);
    void commitPadLocked(Connection& conn, PadChange& pad, std::vector<RetiredSerial>& retired,
                         bool secondRound);
    void updatePadLocked(Controller& ctrl, const ControllerDescriptor& desc);
    void addPadLocked(Connection& conn, Controller& ctrl, PadChange& pad);
    void replugPadLocked(Connection& conn, Controller& ctrl, PadChange& pad,
                         std::vector<RetiredSerial>& retired);
    void refitPadLocked(Connection& conn, Controller& ctrl, PadChange& pad);
    void removePadLocked(Connection& conn, Controller& ctrl, std::vector<RetiredSerial>& retired);
    void bindPadLocked(Connection& conn, Controller& ctrl, const PadChange& pad);
    void vacatePadLocked(Connection& conn, Controller& ctrl, std::vector<RetiredSerial>& retired);
    void vacateLostPads();
    void releaseSettledSerials();
    void vacateLostPadLocked(uint32_t serial, std::vector<RetiredSerial>& retired);
    void takeDescriptorLocked(Controller& ctrl, const ControllerDescriptor& desc);
    bool allocateWaitingLocked(TopologyChange& change);
    ControllerApplyResult applyResultLocked(const Connection& conn, const PadChange& pad) const;
    void publishSessionLocked(Connection& conn, std::chrono::steady_clock::time_point now);
    void publishControllersLocked(Connection& conn);
    void decideScreenLocked(Connection& conn);
    uint64_t screenGrantsMade_ = 0; // under mtx_
    // True when the switch or what this PC can show changed since the last call.
    bool redecideScreenGrants();
    void retireConnectionLocked(Connection& conn, std::vector<RetiredSerial>& retired);
    void settleRetiredLocked(std::vector<RetiredSerial>& retired);
    bool busIdleLocked() const;
    void adjustActivePadsLocked(Connection& conn, int delta);
    void resetControllerStreamState(Controller& ctrl);
    uint16_t activeBitmapLocked(const Connection& conn) const;
    uint32_t allocateSerial();
    bool claimSerialLocked(uint32_t serial);
    void releaseSerial(uint32_t serial);
    void quarantineSerial(uint32_t serial, const std::string& backend);
    RetiredSerial retiring(uint32_t serial) const;
    int countGlobalActiveControllers() const;
    uint32_t takePointerStampLocked();
    void releasePointerLocked(Controller& ctrl);
    void releaseSessionPointerLocked(Connection& conn);
    void releaseConnectionPointerLocked(Connection& conn);
    uint32_t generateUniqueToken();
    void publishSessionKeyLocked(Connection& conn, std::chrono::steady_clock::time_point now);
};
