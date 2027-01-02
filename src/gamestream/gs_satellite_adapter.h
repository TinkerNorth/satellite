// SPDX-License-Identifier: LGPL-3.0-or-later

// Concrete Satellite adapter wiring GameStreamHost end-to-end onto Satellite's
// ScreenService (catalog, offline artwork, capture/encode, virtual display,
// double-refresh, HDR10, 5 ms audio, ABR/LTR feedback) and SessionService
// (virtual gamepads, haptics/LED/adaptive-trigger return path, KBM, pointer,
// touch, pen, and permission-gated clipboard).
#pragma once

#include "core/gamestream_hook.h"
#include "core/screen/external_media_port.h"
#include "core/session_service.h"
#include "core/spsc_ring.h"
#include "core/tracked_mutex.h"
#include "core/worker_wake.h"
#include "gamestream/gs_host.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace satellite::gamestream {

struct GameStreamSatelliteOptions {
    std::filesystem::path isolatedTrustDir; // empty -> in-memory (unit tests)
    std::string bindHost = "0.0.0.0";
    std::string hostName = "Satellite";
    std::string uniqueId; // 32-hex machineId or UUID; auto-formatted if 32 hex chars
                          // Empty -> refreshIdentity has it, or start() fails
    std::string macAddress = "00:00:00:00:00:00";
    std::string localIp = "127.0.0.1";
    bool enableMdns = true;
    bool useEphemeralPortsForTest = false;
    // Optional callback invoked before binding to refresh live IP/MAC/hostname.
    std::function<void(HostIdentity&)> refreshIdentity;
};

// Maps a Windows Virtual-Key code (Moonlight keyboard wire format) to USB HID
// Usage Page 0x07 (Satellite IGamepadPort::submitKeyboard format). 0 = unmapped.
uint16_t vkCodeToHidUsage(uint16_t vk) noexcept;

// Formats a 32-hex machine id as canonical xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx.
std::string formatMachineIdAsUuid(std::string_view raw);

class GameStreamSatelliteAdapter final : public satellite::IGameStreamHostPort,
                                         private IGameStreamAppCatalog,
                                         private IGameStreamMediaBridge,
                                         private IGameStreamInputBridge,
                                         private screen::IExternalMediaSink {
  public:
    GameStreamSatelliteAdapter(GameStreamSatelliteOptions options, SessionService& sessions,
                               screen::IExternalMediaHost* screen, ILogPort* log = nullptr);
    ~GameStreamSatelliteAdapter() override;
    GameStreamSatelliteAdapter(const GameStreamSatelliteAdapter&) = delete;
    GameStreamSatelliteAdapter& operator=(const GameStreamSatelliteAdapter&) = delete;

    // satellite::IGameStreamHostPort
    bool start(uint16_t httpPort, bool allowDoubleRefresh) override;
    void stop() override;
    satellite::GameStreamStatus status() const override;
    bool submitPin(const std::string& pin) override;

    // Direct accessors for admin/tests.
    GameStreamHost& host() noexcept { return host_; }
    const GameStreamHost& host() const noexcept { return host_; }

  private:
    struct PlugCmd {
        uint8_t slot = 0;
        GamepadIdentity identity = GamepadIdentity::Xbox;
    };

    // IGameStreamAppCatalog
    std::vector<AppEntry> listApps() const override;
    std::vector<uint8_t> getAppAssetPng(uint32_t appId) const override;

    // IGameStreamMediaBridge
    bool startSession(const LaunchRequest& request) override;
    bool applyStreamParams(const RtspSessionParams& params) override;
    void stopMediaCapture() override;
    bool beginStreaming(const RtspSessionParams& params) override;
    void stopSessionMedia() override;
    void releaseSessionInputs() override;
    void stopSession() override;
    uint32_t currentAppId() const override;
    void onVideoFeedback(const VideoFeedbackEvent& event) noexcept override;

    // screen::IExternalMediaSink (hot-path zero-lock callbacks)
    void onExternalVideoFrame(const screen::EncodedPicture& picture) noexcept override;
    void onExternalAudioPcm5ms(const float* interleavedPcm, size_t totalSamples) noexcept override;

    // IGameStreamInputBridge (hot-path callbacks from 1 ms control loop)
    void onGamepad(const GamepadState& state) noexcept override;
    void onControllerArrival(const ControllerArrivalEvent& event) noexcept override;
    void onControllerTouchpad(const ControllerTouchpadEvent& event) noexcept override;
    void onControllerMotion(const ControllerMotionEvent& event) noexcept override;
    void onControllerBattery(const ControllerBatteryEvent& event) noexcept override;
    void onKeyboard(const KeyboardEvent& event) noexcept override;
    void onUtf8Text(const Utf8TextEvent& event) noexcept override;
    void onRelativeMouse(const RelativeMouseEvent& event) noexcept override;
    void onAbsoluteMouse(const AbsoluteMouseEvent& event) noexcept override;
    void onMouseButton(const MouseButtonEvent& event) noexcept override;
    void onMouseScroll(const MouseScrollEvent& event) noexcept override;
    void onTouch(const TouchEvent& event) noexcept override;
    void onPen(const PenEvent& event) noexcept override;
    void onClipboardSet(std::string_view utf8) noexcept override;
    size_t readClipboard(char* outBuf, size_t maxBytes) noexcept override;

    // Lock-free feedback thunks invoked from SessionService backend threads.
    static void onBackendRumbleThunk(void* user, uint32_t serial,
                                     const RumbleReport& report) noexcept;
    static void onBackendLightbarThunk(void* user, uint32_t serial, uint8_t r, uint8_t g,
                                       uint8_t b) noexcept;
    static void onBackendTriggersThunk(void* user, uint32_t serial,
                                       const TriggerEffectsReport& report) noexcept;
    static void onBackendPlayerLedsThunk(void* user, uint32_t serial, uint8_t ledMask) noexcept;

    HostIdentity buildLiveIdentity(uint16_t httpPort, bool allowDoubleRefresh) const;
    screen::ExternalMediaRequest buildExternalRequestLocked(const LaunchRequest& launch,
                                                            const RtspSessionParams* rtsp,
                                                            const std::string& resolvedAppId) const;
    std::string resolveAppIdString(uint32_t appId) const;
    void emitHdrModePacket(uint8_t hdrPush) noexcept;
    void flushPendingHdrPush() noexcept;
    MouseButtons mouseButtonsSnapshot() const noexcept;
    void enqueueSlotPlug(uint8_t slot, GamepadIdentity identity) noexcept;
    void startPlugWorker();
    void stopPlugWorker();
    void plugWorkerLoop();
    void releaseAllVirtualControllers();
    void note(LogLevel level, const std::string& message) const;
    bool fail(const std::string& why);

    static GameStreamHostOptions makeHostOptions(const GameStreamSatelliteOptions& options);

    GameStreamSatelliteOptions options_;
    SessionService& sessions_;
    screen::IExternalMediaHost* screen_ = nullptr;
    ILogPort* log_ = nullptr;

    std::mutex startStopMutex_; // one start() or stop() at a time
    std::optional<FileNotice> logged_;
    mutable TrackedMutex stateMutex_{"gamestream.adapter"};
    mutable TrackedMutex catalogMutex_{"gamestream.catalog"};

    uint16_t configuredHttpPort_ = DEFAULT_HTTP_PORT;
    uint16_t configuredHttpsPort_ = DEFAULT_HTTPS_PORT;
    std::atomic<bool> allowDoubleRefresh_{true};
    std::string lastError_;

    // Catalog mapping (GameStream numeric ID <-> Satellite FoundApp::id).
    mutable std::unordered_map<uint32_t, std::string> appIdToString_;

    // Active media session state.
    std::atomic<bool> streamingReady_{false};
    std::atomic<bool> externalMediaStarted_{false};
    std::atomic<bool> lastHdrEnabled_{false};
    std::atomic<uint8_t> pendingHdrPush_{0U}; // 0=none, 1=HDR10, 2=SDR
    std::atomic<uint32_t> mediaCallbackInFlight_{0U};
    std::atomic<uint32_t> activeAppId_{0U};
    std::atomic<uint32_t> activeFps_{60U};
    std::atomic<uint64_t> videoFrameCounter_{0U};
    std::atomic<int64_t> lastVideoPingPollMs_{0};
    std::atomic<int64_t> lastAudioPingPollMs_{0};
    LaunchRequest activeLaunch_{};
    bool hasRtspParams_ = false;
    RtspSessionParams activeRtsp_{};

    // Virtual controller slot <-> SessionService serial mapping (lock-free hot path).
    std::array<std::atomic<uint32_t>, MAX_BACKEND_CONTROLLERS> slotSerial_{};
    std::array<std::atomic<uint8_t>, MAX_BACKEND_CONTROLLERS> slotIdentity_{};
    std::array<std::atomic<bool>, MAX_BACKEND_CONTROLLERS> slotPlugPending_{};
    std::array<std::atomic<uint8_t>, MAX_BACKEND_CONTROLLERS + 1> serialToSlot_{};
    std::array<std::atomic<uint64_t>, MAX_BACKEND_CONTROLLERS> pendingGamepadSeq_{};
    std::array<InputReport, MAX_BACKEND_CONTROLLERS> pendingGamepad_{};
    std::array<std::atomic<bool>, MAX_BACKEND_CONTROLLERS> hasPendingGamepad_{};
    SessionService::ExternalGamepadFeedback feedbackCallbacks_{};

    // Background plug worker so hot-path onGamepad/onControllerArrival never block.
    satellite::SpscRing<PlugCmd, 32> plugQueue_;
    satellite::WorkerWake plugWake_;
    std::atomic<bool> plugStop_{false};
    std::thread plugWorker_;

    // Lock-free mouse button level bitmask (shared between ControlServer thread and /cancel).
    std::atomic<uint8_t> mouseButtonsMask_{0U};

    // Lock-free seqlock clipboard staging buffer (pre-allocated for noexcept hot path).
    std::atomic<uint64_t> clipboardSeq_{0U};
    std::unique_ptr<char[]> clipboardBuf_;
    size_t clipboardLen_ = 0U;

    // Declared last so its network threads stop before any bridge state destructs.
    GameStreamHost host_;
};

} // namespace satellite::gamestream
