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
#include "session/backend_feedback_router.h"
#include "session/hot_input_dispatcher.h"
#include "session/outbound_audio_router.h"
#include "session/serial_pool.h"
#include "session/topology_planner.h"
#include "tracked_mutex.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

inline constexpr const char* UPSERT_ERROR_RNG_UNAVAILABLE = "rngUnavailable";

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
    using RandomBytesFn = std::function<void(uint8_t*, size_t)>;
    void setKeyDeriverEx(KeyDeriverEx fn) { keyDeriverEx_ = std::move(fn); }
    void setRandomBytes(RandomBytesFn fn) { randomBytes_ = std::move(fn); }

    // `audioCodecs` follows the same rule as `keyDeriver`: injected so the core
    // stays libopus-free (scripts/check_core_purity.sh), production wires
    // adapters/audio/opus_codec.h's factory, and it must outlive the service.
    SessionService(IGamepadPort& backend, IClientPort& client, ILogPort& log,
                   KeyDeriver keyDeriver = {}, IAudioCodecFactory* audioCodecs = nullptr,
                   ProcessBarrierFn processBarrier = nullptr);
    ~SessionService();
    SessionService(const SessionService&) = delete;
    SessionService& operator=(const SessionService&) = delete;

    // Host per-direction controller-audio gates (lock-free atomic bitmask).
    using AudioPolicyFn = ControllerAudioPolicy (*)();
    void setAudioPolicy(AudioPolicyFn fn) noexcept;
    void setAudioPolicy(ControllerAudioPolicy policy) noexcept;
    void notifyAudioPolicyChanged() noexcept;

    // Lock-free host mouse-control policy.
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

    // Protocol v8 per-stream input policy and active display binding.
    void setSessionInputPolicy(const std::string& deviceId, bool interactive, bool gamepad,
                               uint32_t displayKey);

    using SessionModeCallback = std::function<void(uint32_t token, const SessionModeMessage&)>;
    using ClipboardCallback = std::function<void(uint32_t token, const ClipboardMessage&)>;
    void setSessionModeCallback(SessionModeCallback cb);
    void setClipboardCallback(ClipboardCallback cb);

    // Lock-free feedback hooks for an external virtual controller owner (such as
    // the opt-in GameStream host).
    using ExternalGamepadFeedback = satellite::session::ExternalGamepadFeedback;

    IGamepadPort& gamepadBackend() noexcept { return backend_; }
    uint32_t allocateExternalController(GamepadIdentity identity,
                                        const ExternalGamepadFeedback* feedback);
    void releaseExternalController(uint32_t serial);

    // The screen half of the host.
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
    bool holdsScreenGrant(const std::string& deviceId) const {
        return screenGrantOf(deviceId) != 0;
    }
    uint64_t screenGrantOf(const std::string& deviceId) const;
    void notifyScreenPolicyChanged();
    void notifyScreenEpochMoved();

    // Lifecycle callbacks fired OUTSIDE SessionService's locks.
    using ActivePadsCallback = std::function<void(int activePads)>;
    using SessionWakeCallback = std::function<void()>;
    using BackendFailureCallback = std::function<void()>;
    void setActivePadsCallback(ActivePadsCallback cb);
    void setSessionWakeCallback(SessionWakeCallback cb);
    void setBackendFailureCallback(BackendFailureCallback cb);
    bool hasActiveSessions() const noexcept {
        return activeSessions_.load(std::memory_order_seq_cst) > 0;
    }

    // Declarative session upsert, keyed on deviceId.
    SessionUpsertResult
    upsertSession(const std::string& deviceId, const std::string& deviceName,
                  const std::string& clientIP, const CryptoKey& pairingKey,
                  const std::vector<ControllerDescriptor>& descriptors, bool requestMouseControl,
                  int protocolVersion = PROTOCOL_VERSION, bool requestScreen = false,
                  bool requestKeyboardControl = false, bool requestClipboard = false);

    // Standalone single-controller upsert (PUT .../controllers/{idx}).
    bool applyController(const std::string& connectionId, const std::string& deviceId,
                         const ControllerDescriptor& desc, ControllerApplyResult& outResult,
                         uint16_t& outEpoch);

    // Removes the slot only; the session lives on.
    bool removeController(const std::string& connectionId, const std::string& deviceId,
                          uint8_t ctrlIdx, uint16_t& outEpoch);

    // Applied state for the reconcile endpoint (GET /api/connections/{id}).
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

    int closeSessionById(const std::string& connectionId, const std::string& deviceId,
                         uint8_t reason, bool notify);
    int closeSessionsForDevice(const std::string& deviceId, uint8_t reason);
    void closeAllSessions(uint8_t reason = CLOSE_REASON_SHUTDOWN);

    // Hot packet & backend feedback entry points.
    bool handleGamepadData(uint32_t token, uint8_t ctrlIdx, const InputReport& input);
    void handleHeartbeat(uint32_t token);
    void handleHeartbeat(uint32_t token, uint32_t clientScreenEpoch);

    void handleRumbleFromBackend(uint32_t serial, const RumbleReport& report,
                                 uint16_t wireDurationMs = RUMBLE_WIRE_DURATION_MS);
    bool handleMotionData(uint32_t token, uint8_t ctrlIdx, const MotionReport& report);
    bool handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx, const BatteryReport& report);
    bool handleTouchpadData(uint32_t token, uint8_t ctrlIdx, const TouchpadReport& report);
    bool handlePointerData(uint32_t token, const TouchpadReport& report);

    bool handleKeyboardData(uint32_t token, const KeyboardReport& report);
    bool handleTextData(uint32_t token, const TextReport& report);
    bool handlePointerAbsData(uint32_t token, const PointerAbsReport& report);
    bool handlePointerRelData(uint32_t token, const PointerRelReport& report);
    bool handleTouchData(uint32_t token, const TouchReport& report);
    bool handlePenData(uint32_t token, const PenReport& report);
    bool handleClipboardData(uint32_t token, const ClipboardMessage& msg);
    bool handleSessionModeData(uint32_t token, const SessionModeMessage& msg);

    void handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g, uint8_t b);
    void handleTriggerEffectsFromBackend(uint32_t serial, const TriggerEffectsReport& report);
    void handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask);
    bool handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq, const uint8_t* opus,
                        size_t opusLen);
    bool handleSpeakerAudioFromBackend(uint32_t serial, const int16_t* stereo48k, size_t frames);
    bool handleHapticAudioFromBackend(uint32_t serial, const int16_t* stereo48k, size_t frames);
    void handleMicLedFromBackend(uint32_t serial, uint8_t state);

    bool testController(const std::string& connectionId, uint8_t ctrlIdx,
                        const std::vector<satellite::FeedbackLane>& lanes,
                        satellite::FeedbackTestPlan& outPlan);

    bool getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                        bool* outSeenCounter = nullptr, int* outSlot = nullptr) const;
    void updatePostDecrypt(uint32_t token, uint32_t counter, const std::string& clientIP,
                           uint16_t clientPort);
    void updatePostDecryptV4(uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder,
                             uint16_t clientPort, int slotHint = -1,
                             std::chrono::steady_clock::time_point now = {});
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
        int64_t connectedAtEpoch;
        uint16_t epoch;
        int activeControllerCount;
        bool mouseControlGranted;
        bool screenGranted;
        int protocolVersion;
        DeviceLinkState linkState;
        struct CtrlInfo {
            uint8_t index;
            uint32_t serial;
            bool active;
            bool pluggedIn;
            HostDisabled hostDisabled;
            uint8_t controllerType;
            uint8_t touchpadMode;
            bool batteryKnown;
            uint8_t batteryLevel;
            uint8_t batteryStatus;
            bool motionCapable;
            bool motionActive;
            bool motionSink;
            bool motionSinkSupportedForType;
            bool motionBackendOk;
            std::string backendId;
            bool touchpadActive;
            bool lightbarCapable;
            bool lightbarKnown;
            uint8_t lightbarR;
            uint8_t lightbarG;
            uint8_t lightbarB;
            MotionReport motion;
            TouchpadReport touchpad;
            uint16_t caps;
            GameOutputKind lastGameOutput;
            int64_t lastGameOutputAtMs;
            uint8_t requestedType;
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
    int64_t uptimeSeconds() const;
    bool isDeviceConnected(const std::string& deviceId) const;
    DeviceLinkState linkStateForDevice(const std::string& deviceId) const;

    int reapTimedOut();
    int refreshRumble();
    void sampleInputActivity(int64_t nowMs);
    void refreshIdleInput();
    void recheckDrivers();

    bool isBackendAvailable() const;
    int totalActiveControllers() const;
    int availableSlots() const;

#ifdef SATELLITE_BUILD_TESTS
    void backdateForTest(uint32_t token, int lastPacketSecondsAgo, int graceSecondsAgo);
    void resetMicRateWindowForTest(uint32_t token, uint8_t ctrlIdx);
    void setSpeakerSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq);
    void setHapticSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq);
    void backdatePointerRefusalLogForTest(uint32_t token, int secondsAgo);
    void backdatePointerRefusalNotifyForTest(uint32_t token, int secondsAgo);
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
    using PadChange = satellite::session::PadChange;
    using RetiredSerial = satellite::session::RetiredSerial;
    using TopologyChange = satellite::session::TopologyChange;

    struct SessionMint {
        Connection row;
        uint32_t token = 0;
        uint8_t salt[SESSION_SALT_SIZE_V7] = {};
        size_t saltLen = SESSION_SALT_SIZE;
        uint8_t key[CRYPTO_KEY_SIZE] = {};
    };

    ConnectionSnapshot::CtrlInfo snapshotController(const Connection& conn,
                                                    const Controller& ctrl) const;
    ConnectionSnapshot snapshotConnection(uint32_t token, const Connection& conn,
                                          std::chrono::steady_clock::time_point now) const;
    static DeviceLinkState linkStateAt(const Connection& conn,
                                       std::chrono::steady_clock::time_point now);
    ControllerAudioPolicy audioPolicy() const noexcept;

    void tellSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) const;
    std::vector<EndedSession> endedSessionsLocked(const std::vector<std::string>& deviceIds) const;
    uint64_t screenGrantOfLocked(const std::string& deviceId) const;
    void decideScreenLocked(Connection& conn);
    bool redecideScreenGrants();

    void drainDeferredCallbacks();
    void notifyActivePads();
    void notifySessionWake();
    void notifyBackendFailure();

    // Topology execution helpers (under topoMtx_).
    void plugPads(TopologyChange& change, bool secondRound);
    void convergePads(Connection& conn, TopologyChange& change);
    void settlePadChange(Connection& conn, TopologyChange& change);
    void unplugRetired(std::vector<RetiredSerial>& retired);
    void finishTeardown(std::vector<RetiredSerial>& retired);
    void closeBusIfIdle(bool idle);
    void vacateLostPads();
    void releaseSettledSerials();

    // State helpers (caller holds mtx_).
    bool findBySerialLocked(uint32_t serial, Connection*& outConn, Controller*& outCtrl);
    Connection* findByDeviceId(const std::string& deviceId);
    Connection* findByConnectionId(const std::string& connectionId);
    const Connection* findByConnectionId(const std::string& connectionId) const;
    const char* prepareSessionMintLocked(const std::string& deviceId, const std::string& deviceName,
                                         const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                                         Connection*& outExisting, SessionMint& mint);
    Connection& adoptSessionLocked(Connection* existing, const std::string& deviceName,
                                   SessionMint& mint);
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
    void vacateLostPadLocked(uint32_t serial, std::vector<RetiredSerial>& retired);
    void takeDescriptorLocked(Controller& ctrl, const ControllerDescriptor& desc);
    void publishSessionLocked(Connection& conn, std::chrono::steady_clock::time_point now);
    void publishSessionKeyLocked(Connection& conn, std::chrono::steady_clock::time_point now);
    void publishControllersLocked(Connection& conn);
    void retireConnectionLocked(Connection& conn, std::vector<RetiredSerial>& retired);
    void settleRetiredLocked(std::vector<RetiredSerial>& retired);
    bool busIdleLocked() const;
    void adjustActivePadsLocked(Connection& conn, int delta);
    void resetControllerStreamState(Controller& ctrl);
    uint16_t activeBitmapLocked(const Connection& conn) const;
    RetiredSerial retiring(uint32_t serial) const;
    int countGlobalActiveControllers() const;
    uint32_t takePointerStampLocked();
    void releasePointerLocked(Controller& ctrl);
    void releaseSessionPointerLocked(Connection& conn);
    void releaseConnectionPointerLocked(Connection& conn);
    static RandomBytesFn defaultRandomBytes();
    uint32_t randomNonZero32Locked();
    uint32_t generateUniqueToken();

    // ---- Members (strict destruction order: collaborators before hot_/workers) ----
    IGamepadPort& backend_;
    IClientPort& client_;
    ILogPort& log_;
    KeyDeriver keyDeriver_;
    KeyDeriverEx keyDeriverEx_;
    RandomBytesFn randomBytes_;
    IAudioCodecFactory* audioCodecs_ = nullptr;
    const std::chrono::steady_clock::time_point startedAt_ = std::chrono::steady_clock::now();

    static constexpr uint8_t AUDIO_POLICY_MIC_BIT = 0x01U;
    static constexpr uint8_t AUDIO_POLICY_SPEAKER_BIT = 0x02U;
    static constexpr uint8_t AUDIO_POLICY_HAPTICS_BIT = 0x04U;
    static constexpr uint8_t AUDIO_POLICY_ALL_BITS =
        static_cast<uint8_t>(static_cast<unsigned>(AUDIO_POLICY_MIC_BIT) |
                             static_cast<unsigned>(AUDIO_POLICY_SPEAKER_BIT) |
                             static_cast<unsigned>(AUDIO_POLICY_HAPTICS_BIT));
    std::atomic<uint8_t> audioPolicyBits_{AUDIO_POLICY_ALL_BITS};
    std::atomic<AudioPolicyFn> audioPolicySource_{nullptr};
    std::atomic<bool> allowMouseControl_{true};
    std::atomic<MousePolicyFn> mousePolicy_{nullptr};
    std::atomic<bool> lastMouseAllowed_{true};
    std::atomic<bool> allowKeyboardControl_{false};
    std::atomic<BoolPolicyFn> keyboardPolicy_{nullptr};
    std::atomic<bool> allowClipboardSync_{false};
    std::atomic<BoolPolicyFn> clipboardPolicy_{nullptr};

    std::atomic<int> activePads_{0};
    std::atomic<int> activeSessions_{0};
    TrackedMutex notifyMtx_{"service.notify"};
    int lastNotifiedActivePads_ = 0;
    ActivePadsCallback activePadsCb_;
    SessionWakeCallback sessionWakeCb_;
    BackendFailureCallback backendFailureCb_;
    SessionModeCallback sessionModeCb_;
    ClipboardCallback clipboardCb_;

    ScreenHost screenHost_;
    bool lastScreenAllowed_ = false;
    HostMediaSupport lastScreenSupport_;
    uint64_t screenGrantsMade_ = 0;

    HotTable hot_;
    RxEpoch rx_;
    PointerWorker pointer_{backend_, log_,     hot_,
                           &rx_,     &client_, [this] { return isMouseControlAllowed(); }};
    MicWorker mic_{backend_, log_, hot_, rx_, audioCodecs_};

    // Inline non-virtual value collaborators (0 extra locks, 0 vtable dispatch).
    satellite::session::BackendFeedbackRouter feedback_{hot_, rx_, client_, startedAt_};
    satellite::session::OutboundAudioRouter outboundAudio_{hot_, rx_,          client_,
                                                           mic_, audioCodecs_, feedback_};
    satellite::session::HotInputDispatcher hotInput_{
        hot_, rx_, backend_, client_, log_, pointer_, mic_, outboundAudio_, activePads_};

    TrackedMutex topoMtx_{"service.topology"};
    mutable TrackedMutex mtx_{"service.state"};
    std::unordered_map<uint32_t, Connection> connections_;
    satellite::session::SerialPool serials_;
    uint32_t nextPlugGen_ = 0;
    uint32_t nextRow_ = 0;
    uint32_t nextPointerStamp_ = 0;
};
