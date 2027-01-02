// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room LGPL-3.0 wire types, constants, lock-free queues, and clean port
// interfaces for Satellite's opt-in GameStream / Sunshine / Apollo / Vibepollo
// host front end. All wire definitions follow MIT Wolf protocol documentation
// and TinkerNorth D-98 specifications.
#pragma once

#include "core/secret.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::gamestream {

// ── Default network ports (opt-in surface; only bound when enabled) ──────────
inline constexpr uint16_t DEFAULT_HTTP_PORT = 47989;
inline constexpr uint16_t DEFAULT_HTTPS_PORT = 47984;
inline constexpr uint16_t DEFAULT_RTSP_PORT = 48010;
inline constexpr uint16_t DEFAULT_VIDEO_PORT = 47998;
inline constexpr uint16_t DEFAULT_CONTROL_PORT = 47999;
inline constexpr uint16_t DEFAULT_AUDIO_PORT = 48000;

inline constexpr const char* MDNS_SERVICE_TYPE = "_nvstream._tcp.local.";
inline constexpr const char* APP_VERSION = "7.1.431.-1";
inline constexpr const char* GFE_VERSION = "3.23.0.74";

// ── ServerCodecModeSupport bitmask ───────────────────────────────────────────
inline constexpr uint32_t SCM_H264 = 0x00000001U;
inline constexpr uint32_t SCM_HEVC = 0x00000100U;
inline constexpr uint32_t SCM_HEVC_MAIN10 = 0x00000200U;
inline constexpr uint32_t SCM_AV1_MAIN8 = 0x00010000U;
inline constexpr uint32_t SCM_AV1_MAIN10 = 0x00020000U;
inline constexpr uint32_t SCM_H264_HIGH8_444 = 0x00040000U;
inline constexpr uint32_t SCM_HEVC_REXT8_444 = 0x00080000U;
inline constexpr uint32_t SCM_HEVC_REXT10_444 = 0x00100000U;
inline constexpr uint32_t SCM_AV1_HIGH8_444 = 0x00200000U;
inline constexpr uint32_t SCM_AV1_HIGH10_444 = 0x00400000U;
inline constexpr uint32_t SCM_PYROWAVE_8 = 0x08000000U;
inline constexpr uint32_t SCM_PYROWAVE_10 = 0x10000000U;

// ── Sunshine / Moonlight encryption & feature flags ──────────────────────────
inline constexpr uint32_t SS_ENC_CONTROL_V2 = 0x01U;
inline constexpr uint32_t SS_ENC_VIDEO = 0x02U;
inline constexpr uint32_t SS_ENC_AUDIO = 0x04U;

inline constexpr uint32_t LI_FF_PEN_TOUCH_EVENTS = 0x01U;
inline constexpr uint32_t LI_FF_CONTROLLER_TOUCH_EVENTS = 0x02U;

// ── Apollo granular per-client permission flags ──────────────────────────────
inline constexpr uint32_t PERM_VIEW_STREAMS = 1U << 0U;
inline constexpr uint32_t PERM_LIST_APPS = 1U << 1U;
inline constexpr uint32_t PERM_LAUNCH_APPS = 1U << 2U;
inline constexpr uint32_t PERM_SERVER_COMMANDS = 1U << 3U;
inline constexpr uint32_t PERM_CLIPBOARD_READ = 1U << 4U;
inline constexpr uint32_t PERM_CLIPBOARD_SET = 1U << 5U;
inline constexpr uint32_t PERM_CONTROLLER_INPUT = 1U << 6U;
inline constexpr uint32_t PERM_MOUSE_INPUT = 1U << 7U;
inline constexpr uint32_t PERM_KEYBOARD_INPUT = 1U << 8U;
inline constexpr uint32_t PERM_TOUCH_INPUT = 1U << 9U;
inline constexpr uint32_t PERM_PEN_INPUT = 1U << 10U;

inline constexpr uint32_t PERM_VIEW_ONLY = PERM_VIEW_STREAMS | PERM_LIST_APPS;
inline constexpr uint32_t PERM_ALL = PERM_VIEW_STREAMS | PERM_LIST_APPS | PERM_LAUNCH_APPS |
                                     PERM_SERVER_COMMANDS | PERM_CLIPBOARD_READ |
                                     PERM_CLIPBOARD_SET | PERM_CONTROLLER_INPUT | PERM_MOUSE_INPUT |
                                     PERM_KEYBOARD_INPUT | PERM_TOUCH_INPUT | PERM_PEN_INPUT;

constexpr bool hasPermission(uint32_t mask, uint32_t required) noexcept {
    return (mask & required) == required;
}

// ── Surround audio info constants: (channelMask << 16) | numChannels ─────────
inline constexpr uint32_t SURROUND_INFO_STEREO = 196610U; // (0x0003 << 16) | 2
inline constexpr uint32_t SURROUND_INFO_51 = 4128774U;    // (0x003F << 16) | 6
inline constexpr uint32_t SURROUND_INFO_71 = 104792072U;  // (0x063F << 16) | 8

// ── Control plane packet types (u16 LE) ──────────────────────────────────────
inline constexpr uint16_t PKT_ENCRYPTED = 0x0001U;
inline constexpr uint16_t PKT_TERMINATION_LEGACY = 0x0100U;
inline constexpr uint16_t PKT_TERMINATION = 0x0109U;
inline constexpr uint16_t PKT_RUMBLE_DATA = 0x010BU;
inline constexpr uint16_t PKT_HDR_MODE = 0x010EU;
inline constexpr uint16_t PKT_PERIODIC_PING = 0x0200U;
inline constexpr uint16_t PKT_LOSS_STATS = 0x0201U;
inline constexpr uint16_t PKT_INPUT_DATA = 0x0206U;
inline constexpr uint16_t PKT_INVALIDATE_REF_FRAMES = 0x0301U;
inline constexpr uint16_t PKT_REQUEST_IDR = 0x0302U;
inline constexpr uint16_t PKT_START_A = 0x0305U;
inline constexpr uint16_t PKT_START_B = 0x0307U;
inline constexpr uint16_t PKT_RUMBLE_TRIGGERS = 0x5500U;
inline constexpr uint16_t PKT_MOTION_EVENT = 0x5501U;
inline constexpr uint16_t PKT_RGB_LED = 0x5502U;          // H->C
inline constexpr uint16_t PKT_FRAME_FEC_STATUS = 0x5502U; // C->H
inline constexpr uint16_t PKT_ADAPTIVE_TRIGGERS = 0x5503U;
inline constexpr uint16_t PKT_PLAYER_LEDS = 0x5504U;
inline constexpr uint16_t PKT_CLIPBOARD_SYNC = 0x5510U; // Apollo clipboard extension

inline constexpr uint32_t TERMINATE_REASON_GRACEFUL = 0x80030023U;

// ── Input data sub-types (u32 LE inside 0x0206) ──────────────────────────────
inline constexpr uint32_t INPUT_KEYBOARD_DOWN = 0x00000003U;
inline constexpr uint32_t INPUT_KEYBOARD_UP = 0x00000004U;
inline constexpr uint32_t INPUT_MOUSE_MOVE_ABS = 0x00000005U;
inline constexpr uint32_t INPUT_MOUSE_MOVE_REL = 0x00000007U;
inline constexpr uint32_t INPUT_MOUSE_BUTTON_DOWN = 0x00000008U;
inline constexpr uint32_t INPUT_MOUSE_BUTTON_UP = 0x00000009U;
inline constexpr uint32_t INPUT_MOUSE_SCROLL = 0x0000000AU;
inline constexpr uint32_t INPUT_CONTROLLER_MULTI = 0x0000000CU;
inline constexpr uint32_t INPUT_UTF8_TEXT = 0x00000017U;
inline constexpr uint32_t INPUT_MULTI_TOUCH = 0x55000001U;
inline constexpr uint32_t INPUT_PEN = 0x55000002U;
inline constexpr uint32_t INPUT_MOUSE_HSCROLL = 0x55000003U;
inline constexpr uint32_t INPUT_CONTROLLER_ARRIVAL = 0x55000004U;
inline constexpr uint32_t INPUT_CONTROLLER_TOUCH = 0x55000005U;
inline constexpr uint32_t INPUT_CONTROLLER_MOTION = 0x55000006U;
inline constexpr uint32_t INPUT_CONTROLLER_BATTERY = 0x55000007U;
inline constexpr uint32_t INPUT_CLIPBOARD_SET = 0x55000010U;

// ── Host identity & capability configuration ─────────────────────────────────
struct DisplayModeSpec {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t refreshRate = 60;
};

struct HostIdentity {
    std::string hostName = "Satellite";
    std::string uniqueId = "00000000-0000-0000-0000-000000000001";
    std::string macAddress = "00:00:00:00:00:00";
    std::string localIp = "127.0.0.1";
    uint32_t codecModeSupport = SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10 | SCM_AV1_MAIN8 |
                                SCM_AV1_MAIN10 | SCM_H264_HIGH8_444 | SCM_HEVC_REXT8_444 |
                                SCM_HEVC_REXT10_444 | SCM_AV1_HIGH8_444 | SCM_AV1_HIGH10_444;
    uint32_t maxLumaPixelsHevc = 1869449984U;
    bool hdrSupported = true;
    bool virtualDisplaySupported = true;
    bool doubleRefreshSupported = true;
    bool otpPairSupported = true;
    bool allowEncryptedRtsp = true;
    uint32_t maxControllerSlots = 16;
    uint16_t httpPort = DEFAULT_HTTP_PORT;
    uint16_t httpsPort = DEFAULT_HTTPS_PORT;
    uint16_t rtspPort = DEFAULT_RTSP_PORT;
    uint16_t videoPort = DEFAULT_VIDEO_PORT;
    uint16_t controlPort = DEFAULT_CONTROL_PORT;
    uint16_t audioPort = DEFAULT_AUDIO_PORT;
    std::vector<DisplayModeSpec> displayModes = {
        {1920, 1080, 60},  {1920, 1080, 120}, {2560, 1440, 60},
        {2560, 1440, 120}, {3840, 2160, 60},  {3840, 2160, 120},
    };
};

// ── Catalog entry & session launch / RTSP parameters ─────────────────────────
struct AppEntry {
    uint32_t id = 0;
    std::string title;
    bool hdrSupported = true;
    bool virtualDisplayDefault = false;
};

struct LaunchRequest {
    uint32_t appId = 0;
    std::string clientUuid;
    std::string clientName;
    uint32_t clientPermissions = PERM_VIEW_ONLY;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t refreshRateX100 = 6000;
    bool hdrMode = false;
    bool sops = true;
    bool localAudioPlayMode = false;
    uint32_t surroundAudioInfo = SURROUND_INFO_STEREO;
    uint32_t remoteControllersBitmap = 0;
    SecretArray<16> riKey{};
    uint32_t riKeyId = 0;
    bool virtualDisplay = false;
    bool doubleRefresh = false;
    uint32_t scaleFactor = 100;
    bool resume = false;
};

enum class BitStreamFormat : uint8_t {
    H264 = 0,
    Hevc = 1,
    Av1 = 2,
    PyroWave = 100,
};

struct RtspSessionParams {
    uint32_t clientViewportWd = 1920;
    uint32_t clientViewportHt = 1080;
    uint32_t maxFps = 60;
    uint32_t clientRefreshRateX100 = 6000;
    uint32_t packetSize = 1392;
    uint32_t encoderCscMode = 0;
    uint32_t dynamicRangeMode = 0; // 0=SDR, 1=HDR10
    uint32_t maxNumReferenceFrames = 1;
    uint32_t videoEncoderSlicesPerFrame = 1;
    bool refPicInvalidation = true;
    BitStreamFormat bitStreamFormat = BitStreamFormat::H264;
    uint32_t minBitrateKbps = 5000;
    uint32_t maxBitrateKbps = 20000;
    uint32_t configuredBitrateKbps = 20000;
    bool fecEnable = true;
    uint32_t minRequiredFecPackets = 2;
    uint32_t fecRepairPercent = 20;
    uint32_t chromaSamplingType = 0; // 0=4:2:0, 1=4:4:4
    bool intraRefresh = false;
    uint32_t encryptionEnabled = SS_ENC_CONTROL_V2;
    uint32_t featureFlags = 0;
    uint32_t audioNumChannels = 2;
    uint32_t audioChannelMask = 0x0003U;
    bool audioSurroundEnable = false;
    uint32_t audioQuality = 0;
    uint32_t audioPacketDurationMs = 5;
    bool virtualDisplay = false;
    bool doubleRefresh = false;
    uint32_t scaleFactor = 100;
};

struct HdrMetadata {
    std::array<uint16_t, 6> displayPrimaries{}; // Rx, Ry, Gx, Gy, Bx, By
    uint16_t whitePointX = 0;
    uint16_t whitePointY = 0;
    uint16_t maxDisplayLuminance = 1000;
    uint16_t minDisplayLuminance = 50;
    uint16_t maxContentLightLevel = 1000;
    uint16_t maxFrameAverageLightLevel = 400;
};

// ── Hot-path POD input / feedback events (zero heap allocations) ─────────────
struct GamepadState {
    uint8_t slot = 0;
    uint16_t activeMask = 0;
    uint32_t buttons = 0;
    uint8_t leftTrigger = 0;
    uint8_t rightTrigger = 0;
    int16_t leftX = 0;
    int16_t leftY = 0;
    int16_t rightX = 0;
    int16_t rightY = 0;
};

struct ControllerArrivalEvent {
    uint8_t slot = 0;
    uint8_t type = 0;
    uint8_t capabilities = 0;
    uint32_t supportedButtons = 0;
};

struct ControllerTouchpadEvent {
    uint8_t slot = 0;
    uint8_t eventType = 0;
    uint32_t pointerId = 0;
    float x = 0.0F;
    float y = 0.0F;
    float pressure = 0.0F;
};

struct ControllerMotionEvent {
    uint8_t slot = 0;
    uint8_t motionType = 0; // 1=accel, 2=gyro
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
};

struct ControllerBatteryEvent {
    uint8_t slot = 0;
    uint8_t state = 0;
    uint8_t percentage = 0xFFU;
};

struct KeyboardEvent {
    uint16_t vkCode = 0;
    bool down = false;
    uint8_t modifiers = 0;
    uint8_t flags = 0;
};

struct Utf8TextEvent {
    uint8_t length = 0;
    std::array<char, 64> bytes{};
};

struct RelativeMouseEvent {
    int16_t dx = 0;
    int16_t dy = 0;
};

struct AbsoluteMouseEvent {
    int16_t x = 0;
    int16_t y = 0;
    int16_t refWidth = 0;
    int16_t refHeight = 0;
};

struct MouseButtonEvent {
    uint8_t button = 0;
    bool down = false;
};

struct MouseScrollEvent {
    int16_t delta = 0;
    bool horizontal = false;
};

struct TouchEvent {
    uint8_t eventType = 0;
    uint16_t rotation = 0;
    uint32_t pointerId = 0;
    float x = 0.0F;
    float y = 0.0F;
    float pressureOrDistance = 0.0F;
    float contactAreaMajor = 0.0F;
    float contactAreaMinor = 0.0F;
};

struct PenEvent {
    uint8_t eventType = 0;
    uint8_t toolType = 0;
    uint8_t penButtons = 0;
    uint8_t tilt = 0;
    uint16_t rotation = 0;
    float x = 0.0F;
    float y = 0.0F;
    float pressureOrDistance = 0.0F;
    float contactAreaMajor = 0.0F;
    float contactAreaMinor = 0.0F;
};

struct VideoFeedbackEvent {
    enum class Kind : uint8_t {
        RequestIdr,
        InvalidateRefFrames,
        FrameFecStatus,
    };
    Kind kind = Kind::RequestIdr;
    uint64_t firstLostFrame = 0;
    uint64_t lastLostFrame = 0;
    uint32_t frameIndex = 0;
    uint16_t highestRcvdSeq = 0;
    uint16_t nextContiguousSeq = 0;
    uint16_t missingBeforeHighest = 0;
    uint16_t totalDataShards = 0;
    uint16_t totalParityShards = 0;
    uint16_t receivedDataShards = 0;
    uint16_t receivedParityShards = 0;
    uint8_t fecPct = 0;
    uint8_t blockIndex = 0;
    uint8_t blockCount = 1;
};

struct RumbleFeedback {
    uint16_t slot = 0;
    uint16_t lowFreq = 0;
    uint16_t highFreq = 0;
};

struct TriggerRumbleFeedback {
    uint16_t slot = 0;
    uint16_t leftTrigger = 0;
    uint16_t rightTrigger = 0;
};

struct MotionStateFeedback {
    uint16_t slot = 0;
    uint16_t reportRateHz = 0;
    uint8_t motionType = 0;
};

struct RgbLedFeedback {
    uint16_t slot = 0;
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct AdaptiveTriggerFeedback {
    uint16_t slot = 0;
    uint8_t eventFlags = 0;
    std::array<uint8_t, 11> leftBlock{};
    std::array<uint8_t, 11> rightBlock{};
};

struct PlayerLedsFeedback {
    uint16_t slot = 0;
    uint8_t ledMask = 0;
};

// ── Lock-free SPSC ring buffer (cache-line padded, zero heap allocations) ────
template <typename T, size_t Capacity> class SpscRing {
    static_assert((Capacity & (Capacity - 1U)) == 0U && Capacity >= 2U,
                  "SpscRing capacity must be a power of two >= 2");

  public:
    bool tryPush(const T& item) noexcept {
        const size_t w = write_.value.load(std::memory_order_relaxed);
        const size_t next = (w + 1U) & MASK;
        if (next == read_.value.load(std::memory_order_acquire)) { return false; }
        slots_[w] = item;
        write_.value.store(next, std::memory_order_release);
        return true;
    }

    bool tryPop(T& out) noexcept {
        const size_t r = read_.value.load(std::memory_order_relaxed);
        if (r == write_.value.load(std::memory_order_acquire)) { return false; }
        out = slots_[r];
        read_.value.store((r + 1U) & MASK, std::memory_order_release);
        return true;
    }

    void clear() noexcept {
        read_.value.store(0U, std::memory_order_relaxed);
        write_.value.store(0U, std::memory_order_relaxed);
    }

  private:
    static constexpr size_t MASK = Capacity - 1U;
    static constexpr size_t PAD_BYTES = 64U - sizeof(std::atomic<size_t>);
    struct PaddedIndex {
        std::atomic<size_t> value{0};
        std::array<uint8_t, PAD_BYTES> pad{};
    };
    PaddedIndex write_{};
    PaddedIndex read_{};
    std::array<T, Capacity> slots_{};
};

// ── Clean Port Interfaces (bridges onto Satellite's core services) ───────────
class IGameStreamAppCatalog {
  public:
    virtual ~IGameStreamAppCatalog() = default;
    virtual std::vector<AppEntry> listApps() const = 0;
    virtual std::vector<uint8_t> getAppAssetPng(uint32_t appId) const = 0;
};

class IGameStreamMediaBridge {
  public:
    virtual ~IGameStreamMediaBridge() = default;
    virtual bool startSession(const LaunchRequest& request) = 0;
    virtual bool applyStreamParams(const RtspSessionParams& params) = 0;
    // Stops active capture/sound pipelines before reconfiguring video/audio senders.
    virtual void stopMediaCapture() {}
    // Starts capture/encode & 5 ms audio streaming once RTSP PLAY finishes
    // configuring video, audio, and control senders.
    virtual bool beginStreaming(const RtspSessionParams& /*params*/) { return true; }
    // Stops active capture and external-screen media pipeline. Must be safe to call
    // while holding GameStreamHost::mediaConfigMutex_ (never acquires service.topology).
    virtual void stopSessionMedia() { stopSession(); }
    // Releases virtual controllers and held keyboard/mouse state outside mediaConfigMutex_.
    virtual void releaseSessionInputs() {}
    virtual void stopSession() = 0;
    virtual uint32_t currentAppId() const = 0;
    // Hot-path callback invoked from the zero-lock control receive loop.
    virtual void onVideoFeedback(const VideoFeedbackEvent& event) noexcept = 0;
};

class IGameStreamInputBridge {
  public:
    virtual ~IGameStreamInputBridge() = default;
    virtual void onGamepad(const GamepadState& state) noexcept = 0;
    virtual void onControllerArrival(const ControllerArrivalEvent& event) noexcept = 0;
    virtual void onControllerTouchpad(const ControllerTouchpadEvent& event) noexcept = 0;
    virtual void onControllerMotion(const ControllerMotionEvent& event) noexcept = 0;
    virtual void onControllerBattery(const ControllerBatteryEvent& event) noexcept = 0;
    virtual void onKeyboard(const KeyboardEvent& event) noexcept = 0;
    virtual void onUtf8Text(const Utf8TextEvent& event) noexcept = 0;
    virtual void onRelativeMouse(const RelativeMouseEvent& event) noexcept = 0;
    virtual void onAbsoluteMouse(const AbsoluteMouseEvent& event) noexcept = 0;
    virtual void onMouseButton(const MouseButtonEvent& event) noexcept = 0;
    virtual void onMouseScroll(const MouseScrollEvent& event) noexcept = 0;
    virtual void onTouch(const TouchEvent& event) noexcept = 0;
    virtual void onPen(const PenEvent& event) noexcept = 0;
    virtual void onClipboardSet(std::string_view utf8) noexcept = 0;
    virtual size_t readClipboard(char* outBuf, size_t maxBytes) noexcept = 0;
};

} // namespace satellite::gamestream
