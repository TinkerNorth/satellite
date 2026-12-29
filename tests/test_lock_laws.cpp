// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "adapters/audio/opus_codec.h"
#include "adapters/client_adapter.h"
#include "adapters/log_adapter.h"
#include "app/audio_settings.h"
#include "app/screen_settings.h"
#include "core/byte_order.h"
#include "core/hidmaestro_device_watch.h"
#include "core/config_effects.h"
#include "core/event_broadcaster.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/log_writer.h"
#include "core/session_service.h"
#include "core/tracked_mutex.h"
#include "gamestream/gs_satellite_adapter.h"
#include "net/admin_json.h"
#include "net/inner_dispatch.h"
#include "net/pairing_service.h"
#include "net/session_crypto.h"

#if defined(_WIN32) || defined(__linux__)
#include "process_barrier.h"
#endif

#ifdef _WIN32
#include <mmsystem.h>

#include "core/gamepad_mux.h"
#include "hidmaestro_adapter.h"
#include "hidmaestro_audio_wire.h"
#include "hidmaestro_helper_client.h"
#include "hidmaestro_version_fixture.h"
#include "hidmaestro_wire.h"
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_display_probe.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_picture_support_adapter.h"
#include "tray_icon.h"
#include "vigem_adapter.h"
#else
#include <stdlib.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"
#endif

#ifdef __linux__
#include "platform/linux/screen/linux_picture_port.h"
#include "platform/linux/screen/linux_sound.h"
#endif

#include <sodium.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "app/cast_media_bridge.h"
#include "cast_loopback.h"
#include "cast_webrtc_peer.h"
#include "core/role_owned.h"
#include "screen_host_fixture.h"
#include "test_util.h"

namespace {

using Clock = std::chrono::steady_clock;

enum class Allowance : uint8_t { ByDesign, Debt };

const char* allowanceName(Allowance why) {
    return why == Allowance::ByDesign ? "by design" : "debt";
}

struct LockName {
    const char* lock;
    Allowance why;
};

struct LockPair {
    const char* first;
    const char* second;
    Allowance why;
};

constexpr std::span<const LockName> RECEIVE_MAY_ACQUIRE{};

constexpr LockName LIFECYCLE_MAY_HOLD[] = {
    {"service.topology", Allowance::ByDesign},
};

#ifdef _WIN32
constexpr LockName HELPER_PIPE_MAY_HOLD[] = {
    {"hidmaestro.helper", Allowance::ByDesign},
    {"service.topology", Allowance::ByDesign},
};
#endif

constexpr LockPair BLOCKING_MAY_HOLD[] = {
    {"autostart.write", "config.effects", Allowance::ByDesign},
    {"backend.lifecycle", "service.topology", Allowance::ByDesign},
    {"crash.toggle", "config.effects", Allowance::ByDesign},
#ifdef _WIN32
    {"helper.pipe", "hidmaestro.helper", Allowance::ByDesign},
    {"helper.pipe", "service.topology", Allowance::ByDesign},
    {"thread.join", "service.topology", Allowance::ByDesign},
    {"vigem.pnp", "service.topology", Allowance::ByDesign},
#endif
};

constexpr LockPair ORDER_MAY_NEST[] = {
    {"config.effects", "config.snapshot", Allowance::ByDesign},
    {"config.write", "config.snapshot", Allowance::ByDesign},
    {"gamestream.host", "gamestream.httpIdentity", Allowance::ByDesign},
    {"gamestream.host", "gamestream.rtsp", Allowance::ByDesign},
    {"gamestream.host", "gamestream.trustStore", Allowance::ByDesign},
    {"gamestream.media_cfg", "gamestream.adapter", Allowance::ByDesign},
    {"gamestream.media_cfg", "gamestream.host", Allowance::ByDesign},
    {"gamestream.media_cfg", "screen.state", Allowance::ByDesign},
    {"service.topology", "service.state", Allowance::ByDesign},
#ifdef _WIN32
    {"service.topology", "config.snapshot", Allowance::ByDesign},
    {"service.topology", "hidmaestro.bus", Allowance::ByDesign},
    {"service.topology", "hidmaestro.helper", Allowance::ByDesign},
    {"service.topology", "vigem.bus", Allowance::ByDesign},
#endif
};

constexpr int COLD_ROUNDS = 24;
constexpr int REAP_ROUND_EVERY = 6;
constexpr auto RECEIVE_TICK = std::chrono::microseconds(500);
constexpr auto COLD_TICK = std::chrono::milliseconds(4);
constexpr auto WORKER_TICK = std::chrono::milliseconds(2);
constexpr auto PLUG_TIME = std::chrono::milliseconds(2);
constexpr auto DASHBOARD_TICK = std::chrono::milliseconds(5);
constexpr size_t DASHBOARD_STREAMS = 2;
constexpr auto WAIT_LIMIT = std::chrono::seconds(60);
constexpr int REAP_SILENCE_SEC = 60;
constexpr uint32_t MOTION_EVERY = 2;
constexpr uint32_t TOUCHPAD_EVERY = 4;
constexpr uint32_t MIC_EVERY = 20;
constexpr uint32_t HEARTBEAT_EVERY = 25;
constexpr uint32_t BATTERY_EVERY = 50;
constexpr uint32_t REAP_EVERY = 5;
constexpr int OPUS_FRAMES = 8;
constexpr double PI = 3.141592653589793;
constexpr double TONE_HZ = 440.0;
constexpr double TONE_AMPLITUDE = 8000.0;
constexpr size_t OPUS_PACKET_LIMIT = 512;
constexpr size_t MOTION_AXES = 6;
constexpr uint32_t MOTION_DELTA_US = 2000;
constexpr uint8_t BATTERY_LEVEL = 80;
constexpr uint8_t TOUCH_TRACKING_ID = 7;
constexpr uint32_t TOUCH_MS_PER_FRAME = 8;
constexpr uint16_t FIRST_PORT = 41000;
constexpr uint32_t SENDER_IPV4 = 0x0100007fu;
constexpr uint16_t GAMEPAD_DATA_MIN_LEN = 1 + INPUT_WIRE_PAYLOAD_BYTES_V1;
constexpr double NANOS_PER_MICRO = 1000.0;

using NameSet = std::set<std::string>;
using PairSet = std::set<std::pair<std::string, std::string>>;

class DiscardingLogSink : public satellite::ILogSink {
  public:
    bool write(std::string_view) override { return true; }
    bool flush() override { return true; }
    bool rotateIfDue() override { return false; }
    void purge() override {}
};

ProcessBarrierFn productionBarrier() {
#if defined(_WIN32)
    return processbarrier::flushWriteBuffers;
#elif defined(__linux__)
    return processbarrier::registerPrivateExpedited();
#else
    return nullptr;
#endif
}

unsigned long processId() {
#ifdef _WIN32
    return static_cast<unsigned long>(GetCurrentProcessId());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

class ConfigSandbox {
  public:
    ConfigSandbox() : marker_("satellite-lock-laws-" + std::to_string(processId())) {
#ifdef _WIN32
        wchar_t temp[MAX_PATH];
        const DWORD length = GetTempPathW(MAX_PATH, temp);
        if (length == 0 || length >= MAX_PATH) return;
        dir_ = std::filesystem::path(std::wstring(temp, length)) / marker_;
        std::error_code ec;
        std::filesystem::create_directories(dir_, ec);
        if (ec) return;
        ready_ = SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", dir_.wstring().c_str()) != 0;
#else
        std::string pattern = "/tmp/" + marker_ + "-XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const char* made = mkdtemp(buffer.data());
        if (made == nullptr) return;
        dir_ = made;
        ready_ = setenv("SATELLITE_CONFIG_DIR", made, 1) == 0;
#endif
        ready_ = ready_ && configPath().find(marker_) != std::string::npos;
    }

    ~ConfigSandbox() {
        std::error_code ec;
        if (!dir_.empty()) std::filesystem::remove_all(dir_, ec);
#ifdef _WIN32
        SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", nullptr);
#else
        unsetenv("SATELLITE_CONFIG_DIR");
#endif
    }

    ConfigSandbox(const ConfigSandbox&) = delete;
    ConfigSandbox& operator=(const ConfigSandbox&) = delete;

    bool ready() const { return ready_; }

    bool saved() const {
        std::error_code ec;
        return std::filesystem::exists(dir_ / "config.json", ec);
    }

  private:
    const std::string marker_;
    std::filesystem::path dir_;
    bool ready_ = false;
};

struct Credentials {
    uint32_t token = 0;
    CryptoKey key{};
};

class Dish {
  public:
    Dish(std::string id, uint8_t seed, uint16_t port) : id_(std::move(id)), port_(port) {
        for (size_t i = 0; i < pairingKey_.size(); ++i) {
            pairingKey_[i] = static_cast<uint8_t>(seed + i);
        }
    }

    Dish(const Dish&) = delete;
    Dish& operator=(const Dish&) = delete;

    const std::string& id() const { return id_; }
    std::string name() const { return "Lock law " + id_; }
    std::string ip() const { return "127.0.0.1"; }
    uint16_t port() const { return port_; }
    const CryptoKey& pairingKey() const { return pairingKey_; }
    std::string keyHex() const { return hexEncode(pairingKey_.data(), pairingKey_.size()); }

    void adopt(const SessionUpsertResult& result) {
        if (!result.ok) return;
        auto credentials = std::make_unique<Credentials>();
        credentials->token = result.token;
        deriveSessionKey(pairingKey_.data(), result.sessionSalt, result.token,
                         credentials->key.data());
        std::lock_guard<std::mutex> lk(mtx_);
        current_.store(credentials.get(), std::memory_order_release);
        issued_.push_back(std::move(credentials));
    }

    const Credentials* current() const { return current_.load(std::memory_order_acquire); }

    uint32_t nextCounter(const Credentials* credentials) {
        if (credentials != sealedWith_) {
            sealedWith_ = credentials;
            counter_ = 0;
        }
        return ++counter_;
    }

  private:
    const std::string id_;
    const uint16_t port_;
    CryptoKey pairingKey_{};
    std::mutex mtx_;
    std::atomic<const Credentials*> current_{nullptr};
    std::vector<std::unique_ptr<Credentials>> issued_;
    const Credentials* sealedWith_ = nullptr;
    uint32_t counter_ = 0;
};

ControllerDescriptor pad(uint8_t index, uint8_t type, uint16_t caps = 0,
                         uint8_t touchpadMode = TOUCHPAD_MODE_OFF) {
    ControllerDescriptor descriptor;
    descriptor.ctrlIdx = index;
    descriptor.type = type;
    descriptor.caps = caps;
    descriptor.touchpadMode = touchpadMode;
    return descriptor;
}

SessionUpsertResult put(SessionService& svc, Dish& dish,
                        const std::vector<ControllerDescriptor>& pads, bool mouse = false,
                        bool screen = false, bool keyboard = false, bool clipboard = false) {
    const SessionUpsertResult result =
        svc.upsertSession(dish.id(), dish.name(), dish.ip(), dish.pairingKey(), pads, mouse,
                          PROTOCOL_VERSION, screen, keyboard, clipboard);
    dish.adopt(result);
    return result;
}

void pairInConfig(const std::vector<const Dish*>& dishes) {
    Config cfg;
    cfg.controllerAudio = false;
    cfg.allowMouseControl = true;
    cfg.allowKeyboardControl = true;
    for (const Dish* dish : dishes) {
        PairedDevice device;
        device.id = dish->id();
        device.name = dish->name();
        device.lastIP = dish->ip();
        device.pairedAt = "2026-10-27";
        device.sharedKeyHex = dish->keyHex();
        cfg.pairedDevices.push_back(device);
    }
    g_configStore = std::make_unique<ConfigStore>(std::move(cfg), saveConfig);
}

class LifecycleWatch {
  public:
    void check(const std::string& where, bool lifecycleCall) {
        const std::vector<std::string> held = lockstats::heldByThisThread();
        std::lock_guard<std::mutex> lk(mtx_);
        calls_++;
        const bool topology = std::find(held.begin(), held.end(), "service.topology") != held.end();
        if (lifecycleCall && !topology) unguarded_.insert(where);
        for (const std::string& lock : held) held_.insert(lock);
    }

    int calls() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return calls_;
    }

    NameSet held() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return held_;
    }

    NameSet unguarded() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return unguarded_;
    }

  private:
    mutable std::mutex mtx_;
    int calls_ = 0;
    NameSet held_;
    NameSet unguarded_;
};

class RoleCalls {
  public:
    void count() {
        calls_[static_cast<size_t>(currentThreadRole())].fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t by(ThreadRole role) const {
        return calls_[static_cast<size_t>(role)].load(std::memory_order_relaxed);
    }

    uint64_t total() const {
        uint64_t sum = 0;
        for (const std::atomic<uint64_t>& calls : calls_) {
            sum += calls.load(std::memory_order_relaxed);
        }
        return sum;
    }

  private:
    std::array<std::atomic<uint64_t>, THREAD_ROLE_COUNT> calls_{};
};

struct WorkerCalls {
    RoleCalls mouse;
    RoleCalls p7Input;
    RoleCalls mic;
};

class LawBackend : public IGamepadPort {
  public:
    LawBackend(LifecycleWatch& watch, WorkerCalls& calls) : watch_(watch), calls_(calls) {}

    bool ensureBusOpen() override {
        watch_.check("mock ensureBusOpen", true);
        busOpen_.store(true);
        return true;
    }

    void closeBus() override {
        watch_.check("mock closeBus", true);
        for (auto& plugged : plugged_) plugged.store(false);
        busOpen_.store(false);
    }

    bool isBusOpen() const override { return busOpen_.load(); }

    bool pluginDevice(uint32_t serial, GamepadIdentity) override {
        watch_.check("mock pluginDevice", true);
        return plug(serial);
    }

    bool supportsIdentity(GamepadIdentity) const override { return true; }

    bool pluginDevicePreferring(uint32_t serial, GamepadIdentity, const std::string&) override {
        watch_.check("mock pluginDevicePreferring", true);
        return plug(serial);
    }

    bool unplugDevice(uint32_t serial) override {
        watch_.check("mock unplugDevice", true);
        if (!valid(serial)) return true;
        if (lost_[serial].exchange(false)) lostUnplugs_++;
        plugged_[serial].store(false);
        return true;
    }

    // What the HIDMaestro watch reports of a pad Windows lost: listed while it
    // is plugged, until the core unplugs it.
    // The tick's hint, read with no lock; the list itself only under the
    // topology lock.
    bool anyLost() const override {
        for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; ++serial) {
            if (lost_[serial].load() && plugged_[serial].load()) return true;
        }
        return false;
    }

    std::vector<uint32_t> lostSerials() const override {
        watch_.check("mock lostSerials", true);
        std::vector<uint32_t> lost;
        for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; ++serial) {
            if (lost_[serial].load() && plugged_[serial].load()) lost.push_back(serial);
        }
        return lost;
    }

    std::vector<SettledSerial> settledSerials() override {
        watch_.check("mock settledSerials", true);
        return {};
    }

    void lose(uint32_t serial) {
        if (valid(serial)) lost_[serial].store(true);
    }

    int lostUnplugs() const { return lostUnplugs_.load(); }

    bool isDevicePlugged(uint32_t serial) const override {
        return valid(serial) && plugged_[serial].load();
    }

    bool submitReport(uint32_t serial, const GamepadReport&) override {
        return isDevicePlugged(serial);
    }

    bool submitMotion(uint32_t serial, const MotionReport&) override {
        return isDevicePlugged(serial);
    }

    bool submitBattery(uint32_t serial, const BatteryReport&) override {
        return isDevicePlugged(serial);
    }

    bool submitTouchpad(uint32_t serial, const TouchpadReport&) override {
        return isDevicePlugged(serial);
    }

    bool submitRelativeMouse(int, int, const MouseButtons&, int) override {
        calls_.mouse.count();
        // Exercise both accepted injection and UIPI refusal notifications
        // (PointerWorker -> RX_POINTER_PARTICIPANT -> ClientAdapter::sendPointerRefused)
        // under the lock laws.
        return (mouseAttempt_.fetch_add(1, std::memory_order_relaxed) % 7) != 3;
    }

    bool supportsRelativeMouse() const override { return true; }
    bool supportsKeyboard() const override { return true; }
    bool supportsAbsolutePointer() const override { return true; }
    bool supportsTouchPen() const override { return true; }

    bool submitKeyboard(uint16_t, uint16_t, uint8_t) override {
        calls_.p7Input.count();
        return true;
    }

    bool submitText(std::string_view) override {
        calls_.p7Input.count();
        return true;
    }

    bool submitAbsolutePointer(uint16_t, uint16_t, const MouseButtons&, uint8_t, int,
                               int) override {
        calls_.p7Input.count();
        return true;
    }

    bool submitTouch(const TouchReport&) override {
        calls_.p7Input.count();
        return true;
    }

    bool submitPen(const PenReport&) override {
        calls_.p7Input.count();
        return true;
    }

    bool submitMicAudioPcm(uint32_t serial, const int16_t*, size_t) override {
        calls_.mic.count();
        return isDevicePlugged(serial);
    }

    bool supportsMotionForType(uint8_t type) const override {
        return controllerTypeHasMotion(type);
    }

    void setRumbleCallback(RumbleCallback cb) override { rumble_ = std::move(cb); }
    void setLightbarCallback(const LightbarCallback& cb) override { lightbar_ = cb; }

    void fireFeedback(uint32_t serial, uint16_t level) {
        RumbleReport report;
        report.strongMagnitude = level;
        report.weakMagnitude = level;
        if (rumble_) rumble_(serial, report);
        if (lightbar_) lightbar_(serial, static_cast<uint8_t>(level & 0xFFU), 0, 0);
    }

  private:
    static bool valid(uint32_t serial) { return serial >= 1 && serial <= MAX_BACKEND_CONTROLLERS; }

    bool plug(uint32_t serial) {
        std::this_thread::sleep_for(PLUG_TIME);
        if (!valid(serial)) return false;
        plugged_[serial].store(true);
        return true;
    }

    LifecycleWatch& watch_;
    WorkerCalls& calls_;
    std::array<std::atomic<bool>, MAX_BACKEND_CONTROLLERS + 1> plugged_{};
    std::array<std::atomic<bool>, MAX_BACKEND_CONTROLLERS + 1> lost_{};
    std::atomic<int> lostUnplugs_{0};
    std::atomic<uint32_t> mouseAttempt_{0};
    std::atomic<bool> busOpen_{false};
    RumbleCallback rumble_;
    LightbarCallback lightbar_;
};

// The serial of the dish's first pad, as the admin view lists it; 0 when the
// dish has no session or no pad.
uint32_t firstPadOf(const SessionService& svc, const Dish& dish) {
    for (const auto& connection : svc.getConnectionsSnapshot().connections) {
        const bool ours = connection.deviceId == dish.id() && !connection.controllers.empty();
        if (ours) return connection.controllers.front().serial;
    }
    return 0;
}

std::vector<std::vector<uint8_t>> encodeMicFrames() {
    std::vector<std::vector<uint8_t>> frames;
    auto encoder = satellite::audio::OpusStreamEncoder::create(satellite::audio::Stream::Mic);
    if (!encoder) return frames;
    const size_t samples = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_MIC_CHANNELS;
    std::vector<int16_t> pcm(samples);
    for (int frame = 0; frame < OPUS_FRAMES; ++frame) {
        for (size_t i = 0; i < samples; ++i) {
            const double t = static_cast<double>(static_cast<size_t>(frame) * samples + i) /
                             static_cast<double>(AUDIO_SAMPLE_RATE_HZ);
            pcm[i] = static_cast<int16_t>(TONE_AMPLITUDE * std::sin(2.0 * PI * TONE_HZ * t));
        }
        std::array<uint8_t, OPUS_PACKET_LIMIT> packet{};
        const size_t bytes = encoder->encode(pcm.data(), static_cast<size_t>(AUDIO_FRAME_SAMPLES),
                                             packet.data(), packet.size());
        if (bytes > 0) frames.emplace_back(packet.begin(), packet.begin() + bytes);
    }
    return frames;
}

std::vector<uint8_t> gamepadPayload(uint8_t index, uint32_t tick) {
    std::vector<uint8_t> payload(GAMEPAD_DATA_MIN_LEN);
    payload[0] = index;
    GamepadReport report;
    report.wButtons = static_cast<uint16_t>(tick);
    report.sThumbRX = static_cast<int16_t>(tick);
    std::memcpy(payload.data() + 1, &report, sizeof(report));
    return payload;
}

std::vector<uint8_t> motionPayload(uint8_t index, uint32_t tick) {
    std::vector<uint8_t> payload(1 + static_cast<size_t>(MOTION_WIRE_PAYLOAD_BYTES));
    payload[0] = index;
    for (size_t axis = 0; axis < MOTION_AXES; ++axis) {
        satellite::writeLE16(payload.data() + 1 + axis * 2, static_cast<uint16_t>(tick + axis));
    }
    satellite::writeLE32(payload.data() + 1 + MOTION_AXES * 2, MOTION_DELTA_US);
    return payload;
}

std::vector<uint8_t> batteryPayload(uint8_t index) {
    return {index, BATTERY_LEVEL, BATTERY_STATUS_DISCHARGING};
}

std::vector<uint8_t> touchpadPayload(uint8_t index, uint32_t frame) {
    std::vector<uint8_t> payload(1 + static_cast<size_t>(TOUCHPAD_WIRE_PAYLOAD_BYTES_V2));
    payload[0] = index;
    uint8_t* touch = payload.data() + 1;
    touch[0] = 0x01;
    touch[2] = TOUCH_TRACKING_ID;
    satellite::writeLE16(touch + 3, static_cast<uint16_t>((frame * 37u) % 30000u));
    satellite::writeLE16(touch + 5, static_cast<uint16_t>((frame * 11u) % 30000u));
    satellite::writeLE32(touch + 12, frame * TOUCH_MS_PER_FRAME);
    return payload;
}

std::vector<uint8_t> pointerPayload(uint32_t frame) {
    std::vector<uint8_t> payload(static_cast<size_t>(TOUCHPAD_WIRE_PAYLOAD_BYTES_V2), 0);
    payload[0] = 0x01;
    payload[2] = TOUCH_TRACKING_ID;
    satellite::writeLE16(payload.data() + 3, static_cast<uint16_t>((frame * 41u) % 30000u));
    satellite::writeLE16(payload.data() + 5, static_cast<uint16_t>((frame * 13u) % 30000u));
    satellite::writeLE32(payload.data() + 12, frame * TOUCH_MS_PER_FRAME);
    return payload;
}

std::vector<uint8_t> micPayload(uint8_t index, uint16_t seq, const std::vector<uint8_t>& opus) {
    std::vector<uint8_t> payload(static_cast<size_t>(AUDIO_WIRE_HEADER_BYTES) + opus.size());
    encodeAudioFrameHeader(payload.data(), index, seq);
    std::memcpy(payload.data() + AUDIO_WIRE_HEADER_BYTES, opus.data(), opus.size());
    return payload;
}

std::vector<uint8_t> keyboardPayload(uint16_t seq) {
    std::vector<uint8_t> payload(static_cast<size_t>(KEYBOARD_WIRE_PAYLOAD_BYTES), 0);
    satellite::writeLE16(payload.data() + 0, seq);
    satellite::writeLE16(payload.data() + 2, 0x0004U); // HID A
    satellite::writeLE16(payload.data() + 4, 0x0000U);
    payload[6] = KEYBOARD_FLAG_DOWN;
    return payload;
}

std::vector<uint8_t> textPayload(uint16_t seq) {
    std::vector<uint8_t> payload(static_cast<size_t>(TEXT_WIRE_HEADER_BYTES) + 2U, 0);
    satellite::writeLE16(payload.data() + 0, seq);
    satellite::writeLE16(payload.data() + 2, 2U);
    payload[TEXT_WIRE_HEADER_BYTES + 0] = 'o';
    payload[TEXT_WIRE_HEADER_BYTES + 1] = 'k';
    return payload;
}

std::vector<uint8_t> pointerAbsPayload(uint16_t seq) {
    std::vector<uint8_t> payload(static_cast<size_t>(POINTER_ABS_WIRE_PAYLOAD_BYTES), 0);
    satellite::writeLE16(payload.data() + 0, seq);
    satellite::writeLE16(payload.data() + 2, 32768U);
    satellite::writeLE16(payload.data() + 4, 32768U);
    payload[7] = POINTER_ABS_FLAG_HAS_MOVE;
    return payload;
}

std::vector<uint8_t> pointerRelPayload() {
    std::vector<uint8_t> payload(static_cast<size_t>(POINTER_REL_WIRE_PAYLOAD_BYTES), 0);
    satellite::writeLE16(payload.data() + 0, 3U);
    satellite::writeLE16(payload.data() + 2, static_cast<uint16_t>(int16_t{-2}));
    return payload;
}

std::vector<uint8_t> touchPayload(uint16_t seq) {
    std::vector<uint8_t> payload(
        static_cast<size_t>(TOUCH_WIRE_HEADER_BYTES + TOUCH_POINT_WIRE_BYTES), 0);
    payload[0] = 1U; // contactCount
    satellite::writeLE16(payload.data() + 2, seq);
    uint8_t* pt = payload.data() + TOUCH_WIRE_HEADER_BYTES;
    satellite::writeLE32(pt + 0, 1U);
    pt[4] = 1U; // down
    satellite::writeLE16(pt + 6, 16384U);
    satellite::writeLE16(pt + 8, 16384U);
    return payload;
}

std::vector<uint8_t> penPayload(uint16_t seq) {
    std::vector<uint8_t> payload(static_cast<size_t>(PEN_WIRE_PAYLOAD_BYTES), 0);
    satellite::writeLE16(payload.data() + 0, seq);
    payload[2] = 1U; // down
    satellite::writeLE16(payload.data() + 4, 20000U);
    satellite::writeLE16(payload.data() + 6, 20000U);
    return payload;
}

std::vector<uint8_t> clipboardPayload(uint32_t transferId) {
    std::vector<uint8_t> payload(static_cast<size_t>(CLIPBOARD_WIRE_HEADER_BYTES) + 4U, 0);
    satellite::writeBE32(payload.data() + 0, transferId);
    satellite::writeBE16(payload.data() + 4, 0U);
    satellite::writeBE16(payload.data() + 6, 1U);
    payload[8] = 0U;
    payload[9] = 0U;
    std::memcpy(payload.data() + CLIPBOARD_WIRE_HEADER_BYTES, "clip", 4U);
    return payload;
}

std::vector<uint8_t> sessionModePayload(uint8_t mode) {
    std::vector<uint8_t> payload(static_cast<size_t>(SESSION_MODE_WIRE_PAYLOAD_BYTES), 0);
    payload[0] = mode;
    return payload;
}

struct StreamPad {
    uint8_t index = 0;
    bool motion = false;
    bool touchpad = false;
    bool mic = false;
};

struct StreamDish {
    Dish* dish = nullptr;
    std::vector<StreamPad> pads;
    bool pointer = false;
    bool protocol7 = false;
};

class ReceiveDriver {
  public:
    ReceiveDriver(SessionService& svc, std::vector<StreamDish> dishes)
        : svc_(svc), dishes_(std::move(dishes)), opus_(encodeMicFrames()) {}

    void run(const std::atomic<bool>& stop) {
        ScopedThreadRole role(ThreadRole::Receive);
        for (uint32_t tick = 0; !stop.load(std::memory_order_acquire); ++tick) {
            for (StreamDish& stream : dishes_) sendTick(stream, tick);
            std::this_thread::sleep_for(RECEIVE_TICK);
        }
    }

    uint64_t handled(uint16_t msgType) const {
        const auto it = handled_.find(msgType);
        return it == handled_.end() ? 0 : it->second;
    }

    bool encoded() const { return !opus_.empty(); }

  private:
    void sendTick(StreamDish& stream, uint32_t tick) {
        Dish& dish = *stream.dish;
        for (const StreamPad& p : stream.pads) {
            send(dish, MSG_GAMEPAD_DATA, gamepadPayload(p.index, tick));
            if (p.motion && tick % MOTION_EVERY == 0) {
                send(dish, MSG_MOTION, motionPayload(p.index, tick));
            }
            if (p.touchpad && tick % TOUCHPAD_EVERY == 0) {
                send(dish, MSG_TOUCHPAD, touchpadPayload(p.index, tick / TOUCHPAD_EVERY));
            }
            if (p.mic && tick % MIC_EVERY == 0 && !opus_.empty()) {
                const auto seq = static_cast<uint16_t>(tick / MIC_EVERY);
                const std::vector<uint8_t>& packet = opus_[seq % opus_.size()];
                send(dish, MSG_MIC_AUDIO, micPayload(p.index, seq, packet));
            }
        }
        if (stream.pointer && tick % TOUCHPAD_EVERY == 0) {
            send(dish, MSG_POINTER, pointerPayload(tick / TOUCHPAD_EVERY));
        }
        if (stream.protocol7 && tick % TOUCHPAD_EVERY == 0) {
            const auto seq = static_cast<uint16_t>((tick / TOUCHPAD_EVERY) + 1U);
            send(dish, MSG_KEYBOARD, keyboardPayload(seq));
            send(dish, MSG_TEXT, textPayload(seq));
            send(dish, MSG_POINTER_ABS, pointerAbsPayload(seq));
            send(dish, MSG_POINTER_REL, pointerRelPayload());
            send(dish, MSG_TOUCH, touchPayload(seq));
            send(dish, MSG_PEN, penPayload(seq));
            send(dish, MSG_CLIPBOARD, clipboardPayload(static_cast<uint32_t>(seq)));
            send(dish, MSG_SESSION_MODE, sessionModePayload(static_cast<uint8_t>(seq & 1U)));
        }
        // A client that never reads its epoch: every heartbeat that names one is
        // answered on this thread.
        if (tick % HEARTBEAT_EVERY == 0) {
            send(dish, MSG_HEARTBEAT_PING,
                 stream.pointer ? std::vector<uint8_t>(HEARTBEAT_SCREEN_EPOCH_BYTES)
                                : std::vector<uint8_t>{});
        }
        if (!stream.pads.empty() && tick % BATTERY_EVERY == 0) {
            send(dish, MSG_BATTERY, batteryPayload(0));
        }
    }

    void send(Dish& dish, uint16_t msgType, const std::vector<uint8_t>& payload) {
        const Credentials* credentials = dish.current();
        if (credentials == nullptr) return;
        std::vector<uint8_t> inner(INNER_HEADER_SIZE + payload.size());
        satellite::writeBE16(inner.data(), msgType);
        satellite::writeBE16(inner.data() + 2, static_cast<uint16_t>(payload.size()));
        if (!payload.empty()) {
            std::memcpy(inner.data() + INNER_HEADER_SIZE, payload.data(), payload.size());
        }
        const uint32_t counter = dish.nextCounter(credentials);
        std::array<uint8_t, UDP_DATAGRAM_MAX_BYTES> datagram{};
        satellite::writeBE32(datagram.data(), credentials->token);
        satellite::writeBE32(datagram.data() + 4, counter);
        unsigned long long sealed = 0;
        if (!encryptPacket(credentials->key.data(), CRYPTO_DIR_CLIENT_TO_SERVER, counter,
                           credentials->token, inner.data(), inner.size(),
                           datagram.data() + HEADER_SIZE, &sealed)) {
            return;
        }
        receive(datagram.data(), static_cast<int>(HEADER_SIZE + sealed), dish.port());
    }

    void receive(uint8_t* buf, int n, uint16_t senderPort) {
        const uint32_t token = satellite::readBE32(buf);
        const uint32_t counter = satellite::readBE32(buf + 4);
        CryptoKey key{};
        uint32_t lastCounter = 0;
        bool seenCounter = false;
        if (!svc_.getDecryptInfo(token, key, lastCounter, &seenCounter)) return;
        if (seenCounter && counter <= lastCounter) return;
        uint8_t* plaintext = buf + HEADER_SIZE;
        const auto ctLen = static_cast<size_t>(n - HEADER_SIZE);
        unsigned long long ptLen = 0;
        if (!decryptPacket(key.data(), CRYPTO_DIR_CLIENT_TO_SERVER, counter, token, plaintext,
                           ctLen, plaintext, &ptLen)) {
            return;
        }
        InnerHeader inner;
        if (!parseInnerHeader(plaintext, static_cast<size_t>(ptLen), inner)) return;
        const uint8_t* payload = plaintext + INNER_HEADER_SIZE;
        if (inner.msgType == MSG_GAMEPAD_DATA && inner.msgLen >= GAMEPAD_DATA_MIN_LEN) {
            const uint8_t ctrlIdx = payload[0];
            const InputReport input = decodeInputReport(payload + 1, inner.msgLen - 1u);
            svc_.handleGamepadDataAndUpdate(token, counter, SENDER_IPV4, senderPort, ctrlIdx,
                                            input);
            handled_[inner.msgType]++;
            return;
        }
        svc_.updatePostDecryptV4(token, counter, SENDER_IPV4, senderPort);
        const DispatchResult dispatched =
            dispatchInnerMessage(svc_, token, inner.msgType, payload, inner.msgLen);
        if (dispatched.handled) handled_[inner.msgType]++;
    }

    SessionService& svc_;
    std::vector<StreamDish> dishes_;
    const std::vector<std::vector<uint8_t>> opus_;
    std::map<uint16_t, uint64_t> handled_;
};

class SettingsProbe {
  public:
    SettingsProbe()
        : effects_(
              satellite::ConfigEffectSinks{[this](bool) { check(); }, [this](bool) { check(); }}) {}

    void post() {
        g_configStore->update([](Config& cfg) {
            cfg.autoStart = !cfg.autoStart;
            cfg.crashReporting = !cfg.crashReporting;
            return true;
        });
        effects_.apply(*g_configStore);
    }

    int applied() const { return applied_.load(); }
    int wrongHolds() const { return wrongHolds_.load(); }

  private:
    void check() {
        applied_++;
        const std::vector<std::string> held = lockstats::heldByThisThread();
        if (held != std::vector<std::string>{"config.effects"}) wrongHolds_++;
    }

    std::atomic<int> applied_{0};
    std::atomic<int> wrongHolds_{0};
    satellite::ConfigEffects effects_;
};

struct ColdTally {
    std::atomic<int> rounds{0};
    std::atomic<int> refused{0};
    std::atomic<int> reaped{0};
    std::atomic<int> snapshots{0};
    std::atomic<int> feedback{0};
    std::atomic<int> audioFrames{0};
    std::atomic<int> dashboardFrames{0};
};

using ColdRound = std::function<void(int round, ColdTally& tally)>;
using FeedbackTick = std::function<void(uint16_t level)>;
using AudioTick = std::function<void(uint32_t tick)>;

void runAdmin(SessionService& svc, SettingsProbe& settings, const std::atomic<bool>& stop,
              ColdTally& tally) {
    ScopedThreadRole role(ThreadRole::HttpAdmin);
    while (!stop.load(std::memory_order_acquire)) {
        const bool built = !buildConnectionsJson(svc).empty() && !buildDevicesJson(svc).empty() &&
                           !buildLogsJson(0).empty();
        if (built) tally.snapshots++;
        settings.post();
        std::this_thread::sleep_for(COLD_TICK);
    }
}

void runViewer(satellite::EventBroadcaster& dashboard, ColdTally& tally) {
    ScopedThreadRole role(ThreadRole::HttpAdmin);
    const std::unique_ptr<satellite::EventBroadcaster::Subscription> stream = dashboard.subscribe();
    while (stream && stream->next()) tally.dashboardFrames++;
}

void runMaintenance(SessionService& svc, const std::atomic<bool>& stop, ColdTally& tally) {
    ScopedThreadRole role(ThreadRole::Maintenance);
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    for (uint32_t tick = 0;; ++tick) {
        const bool done = stop.load(std::memory_order_acquire) && tally.reaped.load() > 0;
        if (done || Clock::now() > deadline) return;
        svc.refreshRumble();
        svc.refreshIdleInput();
        svc.recheckDrivers();
        if (tick % REAP_EVERY == 0) tally.reaped += svc.reapTimedOut();
        std::this_thread::sleep_for(WORKER_TICK);
    }
}

void runFeedback(const FeedbackTick& tickFeedback, const std::atomic<bool>& stop,
                 ColdTally& tally) {
    ScopedThreadRole role(ThreadRole::BackendWorker);
    for (uint16_t level = 1; !stop.load(std::memory_order_acquire); ++level) {
        tickFeedback(level);
        tally.feedback++;
        std::this_thread::sleep_for(WORKER_TICK);
    }
}

void runAudioWorker(const AudioTick& tickAudio, const std::atomic<bool>& stop, ColdTally& tally) {
    ScopedThreadRole role(ThreadRole::AudioWorker);
    for (uint32_t tick = 1; !stop.load(std::memory_order_acquire); ++tick) {
        tickAudio(tick);
        tally.audioFrames++;
        std::this_thread::sleep_for(WORKER_TICK);
    }
}

class LawRun {
  public:
    LawRun(SessionService& svc, std::vector<StreamDish> streams)
        : svc_(svc), receiver_(svc, std::move(streams)) {}

    void run(const ColdRound& coldRound, const FeedbackTick& tickFeedback,
             const AudioTick& tickAudio = {}) {
        std::atomic<bool> stop{false};
        std::thread receive([&] { receiver_.run(stop); });
        std::thread admin([&] { runAdmin(svc_, settings_, stop, tally_); });
        std::thread maintenance([&] { runMaintenance(svc_, stop, tally_); });
        std::thread feedback;
        if (tickFeedback) feedback = std::thread([&] { runFeedback(tickFeedback, stop, tally_); });
        std::thread audioWorker;
        if (tickAudio) audioWorker = std::thread([&] { runAudioWorker(tickAudio, stop, tally_); });
        satellite::EventBroadcaster dashboard(
            [this] { return buildConnectionsJson(svc_) + buildDevicesJson(svc_); },
            satellite::EventBroadcasterOptions{DASHBOARD_STREAMS, DASHBOARD_TICK, true});
        std::vector<std::thread> viewers;
        viewers.reserve(DASHBOARD_STREAMS);
        for (size_t i = 0; i < DASHBOARD_STREAMS; ++i) {
            viewers.emplace_back([&] { runViewer(dashboard, tally_); });
        }
        {
            ScopedThreadRole role(ThreadRole::HttpClient);
            for (int round = 0; round < COLD_ROUNDS; ++round) {
                coldRound(round, tally_);
                tally_.rounds++;
                std::this_thread::sleep_for(COLD_TICK);
            }
        }
        stop.store(true, std::memory_order_release);
        if (audioWorker.joinable()) audioWorker.join();
        if (feedback.joinable()) feedback.join();
        maintenance.join();
        admin.join();
        receive.join();
        dashboard.close();
        for (std::thread& viewer : viewers) viewer.join();
    }

    const ReceiveDriver& receiver() const { return receiver_; }
    const ColdTally& tally() const { return tally_; }
    const SettingsProbe& settings() const { return settings_; }

  private:
    SessionService& svc_;
    ReceiveDriver receiver_;
    ColdTally tally_;
    SettingsProbe settings_;
};

void putOrRefuse(SessionService& svc, Dish& dish, const std::vector<ControllerDescriptor>& pads,
                 ColdTally& tally) {
    if (!put(svc, dish, pads).ok) tally.refused++;
}

void expectTheRunReachedEverything(const std::string& phase, const LawRun& run, bool feedback,
                                   bool checkProtocol7 = false) {
    TEST(phase + ": the receive thread handled every message kind");
    EXPECT(run.receiver().encoded());
    for (const uint16_t kind : {MSG_GAMEPAD_DATA, MSG_HEARTBEAT_PING, MSG_MOTION, MSG_BATTERY,
                                MSG_TOUCHPAD, MSG_POINTER, MSG_MIC_AUDIO}) {
        if (run.receiver().handled(kind) == 0) {
            std::cerr << "  " << phase << ": no message of type " << kind << " was handled\n";
        }
        EXPECT(run.receiver().handled(kind) > 0);
    }
    if (checkProtocol7) {
        for (const uint16_t kind : {MSG_KEYBOARD, MSG_TEXT, MSG_POINTER_ABS, MSG_POINTER_REL,
                                    MSG_TOUCH, MSG_PEN, MSG_CLIPBOARD, MSG_SESSION_MODE}) {
            if (run.receiver().handled(kind) == 0) {
                std::cerr << "  " << phase << ": no Protocol 7 message of type " << kind
                          << " was handled\n";
            }
            EXPECT(run.receiver().handled(kind) > 0);
        }
    }
    TEST(phase + ": every cold thread ran");
    EXPECT_EQ(run.tally().rounds.load(), COLD_ROUNDS);
    EXPECT_EQ(run.tally().refused.load(), 0);
    EXPECT(run.tally().reaped.load() > 0);
    EXPECT(run.tally().snapshots.load() > 0);
    if (feedback) EXPECT(run.tally().feedback.load() > 0);
    TEST(phase + ": the settings route applied its effects, each holding only config.effects");
    EXPECT(run.settings().applied() > 0);
    EXPECT_EQ(run.settings().wrongHolds(), 0);
    TEST(phase + ": the dashboard streams were fed frames by the broadcaster");
    EXPECT(run.tally().dashboardFrames.load() > 0);
}

void runTheServiceOnTheMockBackend(LifecycleWatch& watch, const ConfigSandbox& sandbox,
                                   WorkerCalls& calls) {
    Dish a("dish-a", 0x10, FIRST_PORT);
    Dish b("dish-b", 0x30, FIRST_PORT + 1);
    Dish c("dish-c", 0x50, FIRST_PORT + 2);
    Dish d("dish-d", 0x70, FIRST_PORT + 3);
    Dish r("dish-r", 0x90, FIRST_PORT + 4);
    Dish l("dish-l", 0x98, FIRST_PORT + 5);
    Dish p("dish-p", 0xA8, FIRST_PORT + 6);
    pairInConfig({&a, &b, &c, &r, &l, &p});

    LawBackend backend(watch, calls);
    ClientAdapter client;
    SOCKET txSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (txSock != INVALID_SOCKET) client.setSocket(txSock);
    LogAdapter log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(backend, client, log, deriveSessionKey, &codecs, productionBarrier());
    svc.setAudioPolicy(audioPolicyFromConfig);
    svc.setMousePolicy(mouseControlAllowedFromConfig);
    svc.setKeyboardPolicy([] { return true; });
    svc.setClipboardPolicy([] { return true; });
    std::atomic<uint64_t> clipboardEvents{0U};
    std::atomic<uint64_t> sessionModeEvents{0U};
    svc.setClipboardCallback([&](uint32_t, const ClipboardMessage&) {
        clipboardEvents.fetch_add(1U, std::memory_order_relaxed);
    });
    svc.setSessionModeCallback([&](uint32_t, const SessionModeMessage&) {
        sessionModeEvents.fetch_add(1U, std::memory_order_relaxed);
    });
    satellite::screen::ScreenEpoch screenEpoch;
    svc.setScreenHost({[] { return HostMediaSupport{true, true, true, true}; },
                       screenAllowedFromConfig, &screenEpoch, &client.screenNoticePort()});

    TEST("mock: the streaming sessions open");
    const std::vector<ControllerDescriptor> padsA{
        pad(0, CONTROLLER_TYPE_PLAYSTATION,
            static_cast<uint16_t>(uint32_t{CAP_MOTION} | uint32_t{CAP_RUMBLE}), TOUCHPAD_MODE_DS4),
        pad(1, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE, TOUCHPAD_MODE_MOUSE),
        pad(2, CONTROLLER_TYPE_DUALSENSE,
            static_cast<uint16_t>(uint32_t{CAP_MIC} | uint32_t{CAP_SPEAKER} |
                                  uint32_t{CAP_HAPTIC_AUDIO} | uint32_t{CAP_RUMBLE})),
        pad(3, CONTROLLER_TYPE_XBOX, CAP_RUMBLE),
    };
    const SessionUpsertResult openedA = put(svc, a, padsA, true);
    EXPECT(openedA.ok);
    EXPECT(openedA.mouseControlGranted);
    EXPECT(put(svc, b, {pad(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)}).ok);
    const SessionUpsertResult openedP = put(svc, p, {}, true, true, true, true);
    EXPECT(openedP.ok);
    EXPECT(openedP.mouseControlGranted);
    EXPECT(openedP.keyboardControlGranted);
    EXPECT(openedP.clipboardGranted);

    // Pre-build a 20 ms non-silent 48 kHz stereo PCM buffer for AudioWorker (both
    // Opus waveform and lock-free rumble reduction fallback paths).
    std::array<int16_t, static_cast<size_t>(AUDIO_FRAME_SAMPLES) * 2U> tonePcm{};
    for (size_t i = 0; i < static_cast<size_t>(AUDIO_FRAME_SAMPLES); ++i) {
        const auto s = static_cast<int16_t>(
            12000.0 * std::sin(2.0 * PI * 180.0 * static_cast<double>(i) / 48000.0));
        tonePcm[i * 2U] = s;
        tonePcm[i * 2U + 1U] = s;
    }

    LawRun run(svc, {{&a,
                      {{0, true, true, false},
                       {1, false, true, false},
                       {2, false, false, true},
                       {3, false, false, true}},
                      true,
                      false},
                     {&b, {{0, false, false, true}}, false, false},
                     {&p, {}, true, true}});
    run.run(
        [&](int round, ColdTally& tally) {
            std::vector<ControllerDescriptor> padsB{pad(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)};
            if (round % 2 == 1) padsB.push_back(pad(1, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION));
            const SessionUpsertResult upserted = put(svc, b, padsB);
            if (!upserted.ok) tally.refused++;
            refreshPairedDeviceIdentity(b.id(), b.ip(), b.name());
            ControllerApplyResult applied;
            uint16_t epoch = 0;
            svc.applyController(upserted.connectionId, b.id(), pad(2, CONTROLLER_TYPE_PLAYSTATION),
                                applied, epoch);
            svc.removeController(upserted.connectionId, b.id(), 2, epoch);

            const SessionUpsertResult opened = put(svc, c, {pad(0, CONTROLLER_TYPE_XBOX)});
            if (!opened.ok) tally.refused++;
            svc.closeSessionById(opened.connectionId, c.id(), CLOSE_REASON_REPLACED, false);

            upsertPairedDevice(d.id(), d.name(), d.ip(), d.keyHex());
            putOrRefuse(svc, d, {pad(0, CONTROLLER_TYPE_PLAYSTATION)}, tally);
            std::string rotated;
            rotatePairedDeviceKey(d.id(), d.ip(), rotated);
            svc.closeSessionsForDevice(d.id(), CLOSE_REASON_UNPAIRED);
            forgetPairedDevice(d.id());

            if (round % REAP_ROUND_EVERY == 0) {
                const SessionUpsertResult silent = put(svc, r, {pad(0, CONTROLLER_TYPE_XBOX)});
                if (!silent.ok) tally.refused++;
                svc.backdateForTest(silent.token, REAP_SILENCE_SEC, 1);
            }

            // The backend loses dish l's pad, and the maintenance tick gives it
            // up; the next round's re-PUT plugs it again, as the dish's
            // reconcile loop would.
            putOrRefuse(svc, l, {pad(0, CONTROLLER_TYPE_XBOX)}, tally);

            g_configStore->update([round](Config& cfg) {
                cfg.allowScreen = round % 4 != 0;
                return true;
            });
            svc.notifyScreenPolicyChanged();
            screenEpoch.move();
            svc.notifyScreenEpochMoved();
            backend.lose(firstPadOf(svc, l));
        },
        [&](uint16_t level) {
            for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; ++serial) {
                backend.fireFeedback(serial, level);
            }
        },
        [&](uint32_t) {
            for (uint32_t serial = 1; serial <= 6; ++serial) {
                svc.handleSpeakerAudioFromBackend(serial, tonePcm.data(),
                                                  static_cast<size_t>(AUDIO_FRAME_SAMPLES));
                svc.handleHapticAudioFromBackend(serial, tonePcm.data(),
                                                 static_cast<size_t>(AUDIO_FRAME_SAMPLES));
            }
        });
    const int vacated = backend.lostUnplugs();
    TEST("mock: the screen switch moved the viewer's session epoch while it streamed");
    EXPECT(svc.getSessionView(openedP.connectionId, p.id()).epoch > openedP.epoch);
    TEST(
        "mock: AudioWorker drove both waveform and rumble-reduction audio paths, and ClientAdapter "
        "dispatched packets lock-free");
    EXPECT(run.tally().audioFrames.load() > 0);
    svc.closeAllSessions();
    client.flush();
    if (txSock != INVALID_SOCKET) {
        EXPECT(client.txDispatchedCount() > 0);
        client.setSocket(INVALID_SOCKET);
        closesocket(txSock);
    }

    expectTheRunReachedEverything("mock", run, true, true);
    TEST("mock: deferred clipboard and session-mode callbacks ran off the Receive thread");
    EXPECT(clipboardEvents.load(std::memory_order_relaxed) > 0U);
    EXPECT(sessionModeEvents.load(std::memory_order_relaxed) > 0U);
    TEST("mock: the maintenance tick unplugged the pads the backend lost, under the laws");
    EXPECT(vacated > 0);
    TEST("mock: the pairing service saved the config into the sandbox");
    EXPECT(g_configStore->flush(WAIT_LIMIT));
    EXPECT(sandbox.saved());
    TEST("mock: an unchanged identity refresh publishes nothing, a renamed one publishes the name");
    const std::shared_ptr<const Config> settled = g_configStore->current();
    refreshPairedDeviceIdentity(b.id(), b.ip(), b.name());
    EXPECT(g_configStore->current() == settled);
    const std::string renamed = "Renamed " + b.name();
    refreshPairedDeviceIdentity(b.id(), b.ip(), renamed);
    PairedDevice stored;
    EXPECT(findPairedDevice(b.id(), stored));
    EXPECT_EQ(stored.name, renamed);
    TEST("mock: the backend saw lifecycle calls");
    EXPECT(watch.calls() > 0);
}

#ifdef _WIN32

namespace hm = satellite::hidmaestro;

LifecycleWatch* g_driverWatch = nullptr;

void checkDriver(const char* where) {
    if (g_driverWatch != nullptr) g_driverWatch->check(where, true);
}

constexpr DWORD PIPE_BUFFER = 64 * 1024;

// The shipped policy with a device given up after three ticks gone rather than
// fifteen seconds of them, so a run of a few hundred milliseconds sees it.
hm::WatchPolicy shortGracePolicy() {
    hm::WatchPolicy policy = hm::watchPolicyFor(hm::ProfileBackend::Umdf2, 1.0);
    policy.graceTicks = 3;
    return policy;
}

// Ten of the law run's maintenance ticks.
constexpr std::chrono::milliseconds SEEN_WHOLE_AFTER{20};

class FakeHelper {
  public:
    FakeHelper() = default;
    FakeHelper(const FakeHelper&) = delete;
    FakeHelper& operator=(const FakeHelper&) = delete;

    ~FakeHelper() {
        if (thread_.joinable()) thread_.join();
        for (auto& [serial, slot] : live_) close(slot);
        if (server_ != INVALID_HANDLE_VALUE) CloseHandle(server_);
    }

    HANDLE start() {
        const std::wstring name =
            L"\\\\.\\pipe\\satellite-lock-laws-" + std::to_wstring(GetCurrentProcessId());
        server_ = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, PIPE_BUFFER,
                                   PIPE_BUFFER, 0, nullptr);
        if (server_ == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        HANDLE client = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (client == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        thread_ = std::thread([this] { serve(); });
        return client;
    }

    int plugs() const { return plugs_.load(); }
    int unplugs() const { return unplugs_.load(); }
    int lostUnplugs() const { return lostUnplugs_.load(); }

    // Windows loses this pad's device while the helper lives: the watch block
    // says so, and the pad is unplugged as lost once its grace is out. A pad
    // the maintenance tick has had no time to see whole yet is left alone, since
    // a pad never seen whole is never given up for its devices; one already
    // lost stays so until a new plug replaces it.
    void loseDevice(uint32_t serial) {
        std::lock_guard<std::mutex> lk(liveMtx_);
        const auto it = live_.find(serial);
        if (it == live_.end() || it->second.watchView == nullptr || it->second.lost) return;
        if (std::chrono::steady_clock::now() - it->second.pluggedAt < SEEN_WHOLE_AFTER) return;
        writeCondition(it->second.watchView, hm::WATCH_CONDITION_MISSING);
        it->second.lost = true;
    }

    // Pump a valid stereo 48 kHz audio window into every live composite pad's
    // speaker ring so HidMaestroAdapter::audioLoop runs live on AudioWorker.
    void tickSpeakerAudio() {
        std::array<int16_t, static_cast<size_t>(AUDIO_FRAME_SAMPLES) * 2U> pcm{};
        for (size_t i = 0; i < pcm.size(); ++i) {
            pcm[i] = static_cast<int16_t>(((i & 1U) != 0U) ? 900 : -900);
        }
        std::lock_guard<std::mutex> lk(liveMtx_);
        for (auto& [serial, slot] : live_) {
            if (slot.speakerView == nullptr || slot.speakerAudioEvent == nullptr) continue;
            if (hm::writeAudioSlot(slot.speakerView, serial, slot.speakerSeq++, pcm.data(),
                                   static_cast<uint16_t>(pcm.size()))) {
                SetEvent(slot.speakerAudioEvent);
            }
        }
    }

  private:
    struct Slot {
        HANDLE input = nullptr;
        HANDLE inputEvent = nullptr;
        HANDLE companionEvent = nullptr;
        HANDLE output = nullptr;
        HANDLE outputEvent = nullptr;
        HANDLE version = nullptr;
        HANDLE watch = nullptr;
        uint8_t* watchView = nullptr;
        HANDLE speakerAudio = nullptr;
        HANDLE speakerAudioEvent = nullptr;
        uint8_t* speakerView = nullptr;
        uint16_t speakerSeq = 0;
        bool lost = false;
        std::chrono::steady_clock::time_point pluggedAt{};
    };

    static void close(Slot& slot) {
        if (slot.watchView != nullptr) UnmapViewOfFile(slot.watchView);
        if (slot.speakerView != nullptr) UnmapViewOfFile(slot.speakerView);
        for (HANDLE h :
             {slot.input, slot.inputEvent, slot.companionEvent, slot.output, slot.outputEvent,
              slot.version, slot.watch, slot.speakerAudio, slot.speakerAudioEvent}) {
            if (h != nullptr) CloseHandle(h);
        }
        slot = Slot{};
    }

    // One finished look of the watcher's: the sequence odd while it writes,
    // every presentation the pad has showing `condition`.
    static void writeCondition(uint8_t* block, uint32_t condition) {
        uint8_t* seq = block + hm::WATCH_SEQ_OFFSET;
        satellite::writeLE32(seq, satellite::readLE32(seq) + 1);
        satellite::writeLE32(block + hm::WATCH_PRESENTS_OFFSET, hm::WATCH_PRESENTS_HID);
        satellite::writeLE32(block + hm::WATCH_HID_OFFSET + hm::WATCH_FIELD_CONDITION_OFFSET,
                             condition);
        satellite::writeLE32(seq, satellite::readLE32(seq) + 1);
    }

    // A watch block as the helper has it once it has looked: layout 1, every
    // devnode present.
    static void openWatchBlock(Slot& slot) {
        slot.watch = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(hm::WATCH_BLOCK_SIZE), nullptr);
        slot.watchView = static_cast<uint8_t*>(
            MapViewOfFile(slot.watch, FILE_MAP_WRITE, 0, 0, hm::WATCH_BLOCK_SIZE));
        if (slot.watchView != nullptr) {
            satellite::writeLE32(slot.watchView + hm::WATCH_LAYOUT_OFFSET,
                                 static_cast<uint32_t>(hm::WATCH_LAYOUT));
            writeCondition(slot.watchView, hm::WATCH_CONDITION_PRESENT);
        }
    }

    static HANDLE duplicate(HANDLE h) {
        HANDLE out = nullptr;
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        return out;
    }

    static HANDLE duplicateReadOnly(HANDLE h) {
        HANDLE out = nullptr;
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, FILE_MAP_READ, FALSE, 0);
        return out;
    }

    static uint64_t tagFor(uint32_t serial) { return 0x5A7E111700000000ULL | serial; }

    // The section the pinned SDK and its driver leave for this profile, so the
    // adapter's plug check passes and the run reaches the pads.
    static HANDLE versionSection(uint32_t serial, const std::string& profile) {
        const bool composite = profile.find("-composite") != std::string::npos;
        const bool xbox = profile.rfind("xbox-", 0) == 0;
        namespace fx = satellite::hidmaestro::fixture;
        const fx::VersionImage image =
            composite ? fx::pinnedUsbipImage() : fx::pinnedDriverImage(tagFor(serial), xbox);
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            static_cast<DWORD>(image.size()), nullptr);
        void* view = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, image.size());
        if (view != nullptr) std::memcpy(view, image.data(), image.size());
        if (view != nullptr) UnmapViewOfFile(view);
        return section;
    }

    static int64_t handleValue(HANDLE h) {
        return static_cast<int64_t>(reinterpret_cast<uintptr_t>(h));
    }

    void serve() {
        std::string line;
        while (readLine(line)) {
            bool last = false;
            const std::string reply = answer(line, last);
            if (!writeLine(reply) || last) return;
        }
    }

    bool readLine(std::string& line) {
        line.clear();
        for (;;) {
            char ch = 0;
            DWORD read = 0;
            if ((ReadFile(server_, &ch, 1, &read, nullptr) == 0) || read != 1) return false;
            if (ch == '\n') return true;
            line.push_back(ch);
        }
    }

    bool writeLine(std::string reply) {
        reply.push_back('\n');
        DWORD written = 0;
        const BOOL ok =
            WriteFile(server_, reply.data(), static_cast<DWORD>(reply.size()), &written, nullptr);
        return ok != 0 && written == reply.size();
    }

    std::string answer(const std::string& request, bool& last) {
        satellite::Json j;
        if (!satellite::jsonParse(request, j)) return R"({"ok":false})";
        const std::string op = satellite::jsonStr(j, "op");
        const auto serial = static_cast<uint32_t>(satellite::jsonInt(j, "serial", 0));
        if (op == "hello") return R"({"ok":true,"protocol":2})";
        if (op == "plug") return plug(serial, satellite::jsonStr(j, "profile"));
        if (op == "unplug") unplug(serial);
        if (op == "shutdown") last = true;
        return R"({"ok":true})";
    }

    std::string plug(uint32_t serial, const std::string& profile) {
        unplug(serial);
        Slot slot;
        slot.input = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(hm::INPUT_SECTION_SIZE), nullptr);
        slot.inputEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        slot.companionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        slot.output = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                         static_cast<DWORD>(hm::OUTPUT_SECTION_SIZE), nullptr);
        slot.outputEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        slot.version = versionSection(serial, profile);
        openWatchBlock(slot);
        slot.pluggedAt = std::chrono::steady_clock::now();
        const bool isComposite = profile.find("-composite") != std::string::npos;
        if (isComposite) {
            slot.speakerAudio =
                CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                   static_cast<DWORD>(hm::AUDIO_SECTION_SIZE), nullptr);
            slot.speakerAudioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (slot.speakerAudio != nullptr) {
                slot.speakerView = static_cast<uint8_t*>(
                    MapViewOfFile(slot.speakerAudio, FILE_MAP_WRITE, 0, 0, hm::AUDIO_SECTION_SIZE));
                if (slot.speakerView != nullptr) {
                    std::memset(slot.speakerView, 0, hm::AUDIO_SECTION_SIZE);
                }
            }
        }
        satellite::JsonOut reply;
        reply["ok"] = true;
        reply["index"] = serial;
        reply["input"] = handleValue(duplicate(slot.input));
        reply["inputEvent"] = handleValue(duplicate(slot.inputEvent));
        reply["companionEvent"] = handleValue(duplicate(slot.companionEvent));
        reply["output"] = handleValue(duplicate(slot.output));
        reply["outputEvent"] = handleValue(duplicate(slot.outputEvent));
        reply["version"] = handleValue(duplicateReadOnly(slot.version));
        reply["identityTag"] = tagFor(serial);
        reply["usbip"] = isComposite;
        reply["watch"] = handleValue(duplicateReadOnly(slot.watch));
        if (isComposite && slot.speakerAudio != nullptr && slot.speakerAudioEvent != nullptr) {
            reply["speakerAudio"] = handleValue(duplicateReadOnly(slot.speakerAudio));
            reply["speakerAudioEvent"] = handleValue(duplicate(slot.speakerAudioEvent));
            reply["speakerChannels"] = 2;
            reply["speakerRateHz"] = 48000;
        }
        {
            std::lock_guard<std::mutex> lk(liveMtx_);
            live_[serial] = slot;
        }
        plugs_++;
        return satellite::jsonDump(reply);
    }

    void unplug(uint32_t serial) {
        std::lock_guard<std::mutex> lk(liveMtx_);
        const auto it = live_.find(serial);
        if (it == live_.end()) return;
        if (it->second.lost) lostUnplugs_++;
        close(it->second);
        live_.erase(it);
        unplugs_++;
    }

    HANDLE server_ = INVALID_HANDLE_VALUE;
    std::thread thread_;
    std::mutex liveMtx_;
    std::map<uint32_t, Slot> live_;
    std::atomic<int> plugs_{0};
    std::atomic<int> unplugs_{0};
    std::atomic<int> lostUnplugs_{0};
};

struct HelperLockUse {
    uint64_t acquisitions = 0;
    uint64_t insideTopology = 0;
};

HelperLockUse g_helperLockUse;

uint64_t acquisitionsOf(const lockstats::Snapshot& snap, const std::string& lock) {
    const lockstats::LockStats* stats = snap.find(lock);
    if (stats == nullptr) return 0;
    uint64_t total = 0;
    for (const lockstats::RoleStats& role : stats->roles) total += role.acquisitions;
    return total;
}

uint64_t nestedCount(const lockstats::Snapshot& snap, const std::string& outer,
                     const std::string& inner) {
    for (const lockstats::NamePair& edge : snap.edges) {
        if (edge.first == outer && edge.second == inner) return edge.count;
    }
    return 0;
}

class CheckedProvisioner : public hm::IHidMaestroProvisioner {
  public:
    CheckedProvisioner(hm::HelperClient& helper, LifecycleWatch& watch)
        : helper_(helper), watch_(watch) {}

    bool installed() const override {
        watch_.check("helper installed", false);
        return true;
    }

    bool isReady() const override {
        watch_.check("helper isReady", false);
        return helper_.isReady();
    }

    bool ensureReady() override {
        watch_.check("helper ensureReady", true);
        return helper_.ensureReady();
    }

    void shutdown() override {
        watch_.check("helper shutdown", false);
        helper_.shutdown();
    }

    bool provision(uint32_t serial, GamepadIdentity identity, bool audio,
                   hm::ProvisionResult& out) override {
        watch_.check("helper provision", true);
        return helper_.provision(serial, identity, audio, out);
    }

    bool deprovision(uint32_t serial, hm::Teardown why) override {
        watch_.check("helper deprovision", true);
        return helper_.deprovision(serial, why);
    }

    std::vector<uint32_t> takeSettledSerials() override { return helper_.takeSettledSerials(); }
    uint64_t liveChannel() const override { return helper_.liveChannel(); }

  private:
    hm::HelperClient& helper_;
    LifecycleWatch& watch_;
};

void runTheServiceOnTheWindowsBackends(LifecycleWatch& watch) {
    Dish w1("dish-w1", 0xA0, FIRST_PORT + 10);
    Dish w2("dish-w2", 0xB0, FIRST_PORT + 11);
    Dish w3("dish-w3", 0xC0, FIRST_PORT + 12);
    Dish w4("dish-w4", 0xD0, FIRST_PORT + 13);
    Dish wr("dish-wr", 0xE0, FIRST_PORT + 14);
    Dish wl("dish-wl", 0xF0, FIRST_PORT + 15);
    pairInConfig({&w1, &w2, &w3, &w4, &wr, &wl});

    FakeHelper fake;
    std::atomic<int> connects{0};
    hm::HelperClient helper;
    hm::HelperClient::TestTransports transports;
    transports.broker = [&fake, &connects] {
        connects++;
        return fake.start();
    };
    helper.setTransportsForTest(std::move(transports));
    helper.connectBrokerInBackground();
    CheckedProvisioner provisioner(helper, watch);
    g_driverWatch = &watch;
    const lockstats::Snapshot beforeRun = lockstats::snapshot();
    {
        ViGEmAdapter vigem;
        LogAdapter log;
        HidMaestroAdapter hidMaestro(provisioner, log, controllerAudioEnabled);
        hidMaestro.setWatchPolicyForTest(shortGracePolicy());
        satellite::GamepadMux mux({&vigem, &hidMaestro});
        ClientAdapter client;
        satellite::audio::OpusCodecFactory codecs;
        SessionService svc(mux, client, log, deriveSessionKey, &codecs, productionBarrier());
        svc.setAudioPolicy(audioPolicyFromConfig);
        svc.setMousePolicy(mouseControlAllowedFromConfig);
        satellite::screen::ScreenEpoch screenEpoch;
        svc.setScreenHost({[] { return HostMediaSupport{}; }, screenAllowedFromConfig, &screenEpoch,
                           &client.screenNoticePort()});

        TEST("windows: the streaming sessions open on both backends");
        EXPECT(put(svc, w1, {pad(0, CONTROLLER_TYPE_XBOX)}, true).ok);
        EXPECT(
            put(svc, w2, {pad(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4)}).ok);
        EXPECT(put(svc, w3,
                   {pad(0, CONTROLLER_TYPE_DUALSENSE, CAP_MOTION | CAP_MIC, TOUCHPAD_MODE_DS4)})
                   .ok);

        LawRun run(svc, {{&w1, {{0, false, false, false}}, true},
                         {&w2, {{0, true, true, false}}, false},
                         {&w3, {{0, true, true, true}}, false}});
        run.run(
            [&](int round, ColdTally& tally) {
                const bool grow = round % 2 == 1;
                std::vector<ControllerDescriptor> padsW2{
                    pad(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4)};
                if (grow) padsW2.push_back(pad(1, CONTROLLER_TYPE_XBOX));
                putOrRefuse(svc, w2, padsW2, tally);
                std::vector<ControllerDescriptor> padsW3{
                    pad(0, CONTROLLER_TYPE_DUALSENSE, CAP_MOTION | CAP_MIC, TOUCHPAD_MODE_DS4)};
                if (grow) padsW3.push_back(pad(1, CONTROLLER_TYPE_SWITCHPRO));
                putOrRefuse(svc, w3, padsW3, tally);
                refreshPairedDeviceIdentity(w3.id(), w3.ip(), w3.name());

                const SessionUpsertResult opened =
                    put(svc, w4, {pad(0, CONTROLLER_TYPE_SWITCHPRO)});
                if (!opened.ok) tally.refused++;
                svc.closeSessionById(opened.connectionId, w4.id(), CLOSE_REASON_REPLACED, false);

                if (round % REAP_ROUND_EVERY == 0) {
                    const SessionUpsertResult silent = put(svc, wr, {pad(0, CONTROLLER_TYPE_XBOX)});
                    if (!silent.ok) tally.refused++;
                    svc.backdateForTest(silent.token, REAP_SILENCE_SEC, 1);
                }

                // Windows loses dish wl's device: the adapter gives the pad up
                // on the maintenance tick and the core unplugs it through the
                // helper client; the next round's re-PUT plugs it again.
                putOrRefuse(svc, wl, {pad(0, CONTROLLER_TYPE_DUALSENSE)}, tally);
                fake.loseDevice(firstPadOf(svc, wl));
                fake.tickSpeakerAudio();
            },
            FeedbackTick{});
        const int givenUp = fake.lostUnplugs();
        svc.closeAllSessions();

        const lockstats::Snapshot afterRun = lockstats::snapshot();
        g_helperLockUse.acquisitions = acquisitionsOf(afterRun, "hidmaestro.helper") -
                                       acquisitionsOf(beforeRun, "hidmaestro.helper");
        g_helperLockUse.insideTopology =
            nestedCount(afterRun, "service.topology", "hidmaestro.helper") -
            nestedCount(beforeRun, "service.topology", "hidmaestro.helper");

        expectTheRunReachedEverything("windows", run, false);
        TEST("windows: the helper client connected once, in the background, to an in-process "
             "helper over a real pipe");
        EXPECT_EQ(connects.load(), 1);
        TEST("windows: the helper provisioned and removed pads");
        EXPECT(fake.plugs() > 0);
        EXPECT_EQ(fake.unplugs(), fake.plugs());
        TEST(
            "windows: the maintenance tick gave up the pads whose device Windows lost, through the "
            "real adapter and helper client, under the laws");
        EXPECT(givenUp > 0);
    }
    g_driverWatch = nullptr;
}

struct TrayShellCalls {
    RoleCalls roles;
    std::atomic<int> adds{0};
    std::atomic<int> deletes{0};
    std::atomic<int> tooltips{0};
    std::atomic<int> balloons{0};
};

TrayShellCalls g_trayShell;

constexpr UINT TRAY_REFRESH_MS = 20;
constexpr int TRAY_POSTS = 30;
constexpr auto TRAY_POST_TICK = std::chrono::milliseconds(3);
constexpr auto TRAY_WAIT = std::chrono::seconds(10);

BOOL WINAPI recordShellCall(DWORD op, PNOTIFYICONDATAW data) {
    g_trayShell.roles.count();
    if (op == NIM_ADD) {
        g_trayShell.adds++;
    } else if (op == NIM_DELETE) {
        g_trayShell.deletes++;
    } else if (op == NIM_MODIFY && (data->uFlags & NIF_INFO) != 0) {
        g_trayShell.balloons++;
    } else if (op == NIM_MODIFY) {
        g_trayShell.tooltips++;
    }
    return TRUE;
}

LRESULT CALLBACK trayTestProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT result = 0;
    if (trayicon::handleMessage(hwnd, msg, wp, lp, result)) return result;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

class TrayGui {
  public:
    TrayGui() : thread_([this] { run(); }) {
        const Clock::time_point deadline = Clock::now() + TRAY_WAIT;
        while (window_.load() == nullptr && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    ~TrayGui() {
        PostThreadMessageW(threadId_.load(), WM_QUIT, 0, 0);
        thread_.join();
    }

    TrayGui(const TrayGui&) = delete;
    TrayGui& operator=(const TrayGui&) = delete;

    HWND window() const { return window_.load(); }

  private:
    void run() {
        ScopedThreadRole role(ThreadRole::Gui);
        threadId_.store(GetCurrentThreadId());
        WNDCLASSW wc{};
        wc.lpfnWndProc = trayTestProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SatelliteLockLawTray";
        RegisterClassW(&wc);
        HWND hwnd =
            CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Satellite lock law tray",
                            WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
        trayicon::add(hwnd, TRAY_REFRESH_MS);
        window_.store(hwnd);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        trayicon::remove();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    std::atomic<HWND> window_{nullptr};
    std::atomic<DWORD> threadId_{0};
    std::thread thread_;
};

bool waitFor(const std::function<bool()>& done) {
    const Clock::time_point deadline = Clock::now() + TRAY_WAIT;
    while (!done()) {
        if (Clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void runTheTrayOnItsGuiThread() {
    trayicon::setShellNotifyForTest(recordShellCall);
    g_listening.store(false);
    {
        TrayGui gui;
        TEST("tray: the icon comes up on the Gui thread");
        EXPECT(gui.window() != nullptr);
        EXPECT(waitFor([] { return g_trayShell.adds.load() >= 1; }));

        TEST("tray: the window's timer retitles the icon with no other thread asking");
        const int before = g_trayShell.tooltips.load();
        g_listening.store(true);
        EXPECT(waitFor([before] { return g_trayShell.tooltips.load() > before; }));

        TEST("tray: other threads ask through the window and never touch the icon");
        std::thread background([] {
            ScopedThreadRole role(ThreadRole::Background);
            for (int i = 0; i < TRAY_POSTS; ++i) {
                g_listening.store(i % 2 == 0);
                trayicon::requestRefresh();
                std::this_thread::sleep_for(TRAY_POST_TICK);
            }
        });
        std::thread update([] {
            ScopedThreadRole role(ThreadRole::Update);
            for (int i = 0; i < TRAY_POSTS; ++i) {
                trayicon::showBalloon(L"Satellite update ready", L"Version 0.0.0 is available.");
                std::this_thread::sleep_for(TRAY_POST_TICK);
            }
        });
        background.join();
        update.join();
        EXPECT(waitFor([] { return g_trayShell.balloons.load() >= TRAY_POSTS; }));
    }
    trayicon::setShellNotifyForTest(nullptr);
    g_listening.store(false);
}

#endif

NameSet receiveAcquired(const lockstats::Snapshot& snap) {
    NameSet names;
    for (const lockstats::LockStats& lock : snap.locks) {
        if (lock.role(ThreadRole::Receive).touched()) names.insert(lock.name);
    }
    return names;
}

PairSet pairsOf(const std::vector<lockstats::NamePair>& pairs) {
    PairSet out;
    for (const lockstats::NamePair& pair : pairs) out.insert({pair.first, pair.second});
    return out;
}

uint64_t regionHits(const lockstats::Snapshot& snap, const std::string& region) {
    for (const lockstats::RegionHit& hit : snap.regions) {
        if (hit.region == region) return hit.hits;
    }
    return 0;
}

#ifdef _WIN32
NameSet heldDuring(const lockstats::Snapshot& snap, const std::string& region) {
    NameSet names;
    for (const lockstats::NamePair& pair : snap.blocking) {
        if (pair.first == region) names.insert(pair.second);
    }
    return names;
}
#endif

void expectExactly(const std::string& law, const NameSet& observed,
                   std::span<const LockName> listed) {
    TEST(law);
    NameSet names;
    for (const LockName& entry : listed) names.insert(entry.lock);
    for (const std::string& lock : observed) {
        if (names.count(lock) != 0) continue;
        std::cerr << "  " << law << ": " << lock << " is not on the list\n";
        EXPECT(false);
    }
    for (const LockName& entry : listed) {
        if (observed.count(entry.lock) != 0) continue;
        std::cerr << "  " << law << ": " << entry.lock << " (" << allowanceName(entry.why)
                  << ") is listed but no longer observed; delete it\n";
        EXPECT(false);
    }
    EXPECT_EQ(observed.size(), listed.size());
}

void expectExactly(const std::string& law, const PairSet& observed,
                   std::span<const LockPair> listed) {
    TEST(law);
    PairSet pairs;
    for (const LockPair& entry : listed) pairs.insert({entry.first, entry.second});
    for (const auto& [first, second] : observed) {
        if (pairs.count({first, second}) != 0) continue;
        std::cerr << "  " << law << ": (" << first << ", " << second << ") is not on the list\n";
        EXPECT(false);
    }
    for (const LockPair& entry : listed) {
        if (observed.count({entry.first, entry.second}) != 0) continue;
        std::cerr << "  " << law << ": (" << entry.first << ", " << entry.second << ") ("
                  << allowanceName(entry.why) << ") is listed but no longer observed; delete it\n";
        EXPECT(false);
    }
    EXPECT_EQ(observed.size(), listed.size());
}

bool findCycle(const PairSet& edges, std::vector<std::string>& cycle) {
    std::map<std::string, std::vector<std::string>> next;
    for (const auto& [from, to] : edges) next[from].push_back(to);
    std::map<std::string, int> state;
    std::vector<std::string> path;
    std::function<bool(const std::string&)> visit = [&](const std::string& node) {
        state[node] = 1;
        path.push_back(node);
        for (const std::string& to : next[node]) {
            if (state[to] == 1) {
                cycle.assign(std::find(path.begin(), path.end(), to), path.end());
                cycle.push_back(to);
                return true;
            }
            if (state[to] == 0 && visit(to)) return true;
        }
        path.pop_back();
        state[node] = 2;
        return false;
    };
    for (const auto& [from, to] : edges) {
        if (state[from] == 0 && visit(from)) return true;
    }
    return false;
}

void checkTheReceiveLaw(const lockstats::Snapshot& snap) {
    expectExactly("receive law: the locks the receive role takes", receiveAcquired(snap),
                  RECEIVE_MAY_ACQUIRE);
}

void checkTheLifecycleLaw(const LifecycleWatch& watch, const lockstats::Snapshot& snap) {
    TEST("lifecycle law: every backend lifecycle call runs inside a topology change");
    for (const std::string& where : watch.unguarded()) {
        std::cerr << "  lifecycle law: " << where << " ran without service.topology\n";
    }
    EXPECT(watch.unguarded().empty());
    expectExactly("lifecycle law: the locks held across backend lifecycle work", watch.held(),
                  LIFECYCLE_MAY_HOLD);
#ifdef _WIN32
    expectExactly("lifecycle law: the locks held while the helper is involved",
                  heldDuring(snap, "helper.pipe"), HELPER_PIPE_MAY_HOLD);
#else
    (void)snap;
#endif
}

void checkTheBlockingLaw(const lockstats::Snapshot& snap) {
    expectExactly("blocking law: the locks held across marked blocking regions",
                  pairsOf(snap.blocking), BLOCKING_MAY_HOLD);
}

void checkTheOrderLaw(const lockstats::Snapshot& snap) {
    const PairSet edges = pairsOf(snap.edges);
    TEST("order law: the nesting graph has no cycle");
    std::vector<std::string> cycle;
    const bool cyclic = findCycle(edges, cycle);
    if (cyclic) {
        std::cerr << "  order law: cycle";
        for (const std::string& lock : cycle) std::cerr << " " << lock;
        std::cerr << "\n";
    }
    EXPECT(!cyclic);
    expectExactly("order law: every nesting edge is in today's order", edges, ORDER_MAY_NEST);
#ifdef _WIN32
    TEST("order law: hidmaestro.helper is only ever taken inside service.topology");
    EXPECT(g_helperLockUse.acquisitions > 0);
    EXPECT_EQ(g_helperLockUse.insideTopology, g_helperLockUse.acquisitions);
#endif
    TEST("order law: config.effects was taken, and never while service.state or "
         "service.topology was held");
    const lockstats::LockStats* effects = snap.find("config.effects");
    EXPECT(effects != nullptr && effects->role(ThreadRole::HttpAdmin).acquisitions > 0);
    for (const char* outer : {"service.state", "service.topology"}) {
        if (edges.count({outer, "config.effects"}) == 0) continue;
        std::cerr << "  order law: " << outer << " was held while config.effects was taken\n";
        EXPECT(false);
    }
}

void checkTheDashboardLaw(const lockstats::Snapshot& snap) {
    TEST("dashboard law: the broadcaster built its ticks on the Background role, and the streams "
         "took its frame lock on the HttpAdmin role");
    const lockstats::LockStats* state = snap.find("service.state");
    EXPECT(state != nullptr && state->role(ThreadRole::Background).acquisitions > 0);
    const lockstats::LockStats* frame = snap.find("events.broadcast");
    EXPECT(frame != nullptr && frame->role(ThreadRole::Background).acquisitions > 0);
    EXPECT(frame != nullptr && frame->role(ThreadRole::HttpAdmin).acquisitions > 0);
}

// Two devices, the sound moving between them, loss on the way, an app opened and
// closed, a TV reached by Cast, the switch, the check and a session's end: every path
// the screen's threads have.
void runTheScreen() {
    using namespace satellite::screen;
    using namespace satellite::screen::test;
    const ScopedThreadRole role(ThreadRole::HttpClient);
    g_configStore->update([](Config& cfg) {
        cfg.allowScreen = true;
        cfg.screenPort = 0; // ephemeral port for the test
        return true;
    });
    ScreenSettings lockSettings = screenSettingsFromConfig();
    lockSettings.port = screenPortFromConfig;
    ScreenHostFixture host(lockSettings);

    // Exercise LibraryIndexService on ThreadRole::Background + concurrent lookupArt/library/
    // catalogVersion from ThreadRole::HttpClient while streaming to verify library.cache is a
    // strict leaf mutex never nested with screen.state or touched by hot threads.
    const std::filesystem::path artTmpDir =
        std::filesystem::temp_directory_path() /
        ("satellite-lock-laws-art-" + std::to_string(processId()));
    std::error_code artEc;
    std::filesystem::remove_all(artTmpDir, artEc);
    std::filesystem::create_directories(artTmpDir, artEc);
    const std::filesystem::path artFile = artTmpDir / "cover.png";
    {
        std::ofstream f(artFile, std::ios::binary);
        const std::string png("\x89PNG\r\n\x1a\nLOCKLAWART", 18);
        f.write(png.data(), static_cast<std::streamsize>(png.size()));
    }
    LibraryIndexService::Config libCfg;
    libCfg.scanDebounce = std::chrono::milliseconds(10);
    LibraryIndexService libIndex(
        [&] {
            LibraryScanResult res;
            ScannedAppEntry e;
            e.app.id = "steam:42";
            e.app.kind = "game";
            e.app.name = "Lock Law Quest";
            e.app.category = "game";
            e.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                ArtCandidate{artFile, artTmpDir, {}, {}};
            res.entries.push_back(std::move(e));
            return res;
        },
        libCfg);
    libIndex.start();
    libIndex.requestRefresh(/*immediate=*/true);
    EXPECT(waitUntil([&] {
        const auto snap = libIndex.snapshot();
        return snap && snap->catalogVersion >= 1U;
    }));
    host.apps.attachLibraryIndex(&libIndex);

    host.screen.start();
    host.apps.set({{"playnite", "playnite", "Playnite", true}});
    ScreenDevice tv(host, "law-tv");
    ScreenDevice phone(host, "law-phone");
    TEST("screen law: the picture and the sound reach viewers through loss, and move");
    EXPECT(tv.play() == ScreenAnswer::Ok && tv.sees(30) && tv.hears());
    EXPECT(host.screen.catalogVersion() >= 1U);
    EXPECT(!host.screen.library().apps.empty());
    const ArtLookupResult artHit = host.screen.lookupArt("steam:42", AppArtVariant::Cover);
    EXPECT(artHit.status == ArtLookupStatus::Found);
    const ArtLookupResult art304 =
        host.screen.lookupArt("steam:42", AppArtVariant::Cover, artHit.etag);
    EXPECT(art304.status == ArtLookupStatus::NotModified);
    tv.relay->loseDownPercent = 5;
    const uint32_t seen = tv.viewer->frames;
    EXPECT(waitUntil([&] { return tv.viewer->frames >= seen + 30; }));
    EXPECT(phone.ask(phone.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(phone.hears());
    EXPECT(phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "playnite")) ==
           ScreenAnswer::Ok);
    EXPECT(phone.sees());
    host.screen.overview();
    EXPECT(host.screen.closeApp("law-phone", "playnite") == CloseResult::Ok);
    host.sessions.closeSessionsForDevice("law-phone", CLOSE_REASON_KICKED);
    EXPECT(phone.wasTold(EndReason::SessionClosed));
    EXPECT(waitUntil([&] { return !host.keepAwake.awake; }));
    EXPECT(host.screen.check().ok());
    host.cast.set({{4, "cast:4", "TV", "Chromecast"}});
    EXPECT(waitUntil([&] { return !host.screen.castTargets(0).found.empty(); }));
    EXPECT(tv.ask(tv.elsewhere(PictureTarget::Cast, SoundTarget::Picture, "cast:4")) ==
           ScreenAnswer::Ok);
    host.cast.fail(4, EndReason::ViewerFailed);
    EXPECT(tv.endedWith() == EndReason::ViewerFailed);
    g_configStore->update([](Config& cfg) {
        cfg.allowScreen = false;
        return true;
    });
    host.sessions.notifyScreenPolicyChanged();
    EXPECT(waitUntil([&] { return host.socket.port() == 0; }));
    host.apps.attachLibraryIndex(nullptr);
    libIndex.stop();
    std::filesystem::remove_all(artTmpDir, artEc);
}

// The same screen with the real Cast port and real WebRTC media sender: a TV is found
// and proves what it is, live SRTP video & Opus audio flow over shared UDP 9880 with RTCP
// feedback, sound is turned off, and the TV is cut off.
void runTheCastSender() {
    using namespace satellite::cast;
    using namespace satellite::cast::test;
    using namespace satellite::screen;
    using namespace satellite::screen::test;
    const ScopedThreadRole starter(ThreadRole::Gui); // it stops the service as well
    const Keys keys;
    const uint16_t mdnsPort = quietPort();
    const auto media = std::make_shared<CastMediaBridge>();
    CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, media));
    ScreenHostFixture host({}, {}, &control, media);
    host.screen.start();

    CastWebRtcPeer peer;
    Habits habits;
    habits.offerSdp = peer.offerSdp();
    habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
    FakeTv tv(keys, mdnsPort, habits);

    const ScopedThreadRole role(ThreadRole::HttpClient);
    ScreenDevice phone(host, "law-sender");
    TEST("cast law: a TV is found, streams live WebRTC video/audio, and is lost");
    std::vector<CastDevice> found;
    EXPECT(waitUntil([&] {
        found = host.screen.castTargets(0).found;
        return !found.empty();
    }));
    if (found.empty()) return;
    const auto show = [&](SoundTarget sound) {
        return phone.ask(phone.elsewhere(PictureTarget::Cast, sound, found[0].target)) ==
               ScreenAnswer::Ok;
    };
    EXPECT(show(SoundTarget::Picture));
    EXPECT(waitUntil([&] {
        const std::optional<CastPicture> picture = host.screen.overview().castPicture;
        return picture && picture->standing == CastStanding::Showing &&
               peer.videoFrames.load() >= 15 && peer.audioPackets.load() >= 10;
    }));
    peer.triggerDropAndNack(false);
    peer.triggerPli();
    EXPECT(waitUntil([&] { return peer.nackRepaired.load() >= 1; }));
    EXPECT(show(SoundTarget::None));
    tv.cutLink();
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::ViewerLost; }));
    peer.stop();
}

void expectTheRoleTakesNoLock(const lockstats::Snapshot& snap, ThreadRole role, const char* law,
                              const std::string& name) {
    TEST(name);
    for (const lockstats::LockStats& lock : snap.locks) {
        if (!lock.role(role).touched()) continue;
        std::cerr << "  " << law << ": the " << threadRoleName(role) << " role took " << lock.name
                  << "\n";
        EXPECT(false);
    }
}

void checkTheLoggerLaw(const lockstats::Snapshot& snap) {
    expectTheRoleTakesNoLock(snap, ThreadRole::Logger, "logger law",
                             "logger law: the log writer takes no lock");
    TEST("logger law: the log writer reached its sink, where the blocking law sees what it holds");
    EXPECT(regionHits(snap, "log.write") > 0);
}

void checkThePointerLaw(const lockstats::Snapshot& snap, const WorkerCalls& calls) {
    expectTheRoleTakesNoLock(snap, ThreadRole::Pointer, "pointer law",
                             "pointer law: the pointer thread takes no lock");
    TEST("pointer law: the pointer thread injected the mouse, and no other thread did");
    EXPECT(calls.mouse.by(ThreadRole::Pointer) > 0);
    EXPECT_EQ(calls.mouse.total(), calls.mouse.by(ThreadRole::Pointer));
    TEST("pointer law: Protocol 7 KBM/abs-pointer/touch/pen ran exclusively on Pointer");
    EXPECT(calls.p7Input.by(ThreadRole::Pointer) > 0);
    EXPECT_EQ(calls.p7Input.total(), calls.p7Input.by(ThreadRole::Pointer));
}

// Live opt-in GameStream host under the lock laws: RTSP ANNOUNCE+PLAY streaming
// via ScreenService ExternalPictureSink/ExternalSoundSink, live UDP ENet control
// input + clipboard + ABR feedback on ThreadRole::GameStreamControl, and MPSC
// outbound haptics.
void runTheGameStream() {
    using namespace satellite::gamestream;
    using namespace satellite::screen;
    using namespace satellite::screen::test;
    const ScopedThreadRole role(ThreadRole::HttpClient);

    g_configStore->update([](Config& cfg) {
        cfg.allowScreen = true;
        cfg.screenPort = 0;
        return true;
    });
    ScreenSettings lockSettings = screenSettingsFromConfig();
    lockSettings.port = screenPortFromConfig;
    ScreenHostFixture host(lockSettings);
    host.screen.start();

    GameStreamSatelliteOptions opts;
    opts.bindHost = "127.0.0.1";
    opts.hostName = "LockLaw-GS";
    opts.uniqueId = "11223344556677889900aabbccddeeff";
    opts.localIp = "127.0.0.1";
    opts.enableMdns = false;
    opts.useEphemeralPortsForTest = true;

    GameStreamSatelliteAdapter adapter(opts, host.sessions, &host.screen, &host.log);
    TEST("gamestream law: live GameStream host streams video/audio and services UDP control "
         "with zero locks on hot threads");
    EXPECT(adapter.start(0U, true));

    const auto cliId = generateSelfSignedRsa2048("LockLaw-Client");
    EXPECT(cliId.has_value());
    if (!cliId) {
        adapter.stop();
        return;
    }
    const auto paired =
        adapter.host().trustStore().addOrUpdateClient("gs-law-client", "Deck", cliId->certPem);
    EXPECT(paired.has_value());
    if (!paired) {
        adapter.stop();
        return;
    }

    std::atomic<uint64_t> videoPkts{0U};
    std::atomic<uint64_t> audioPkts{0U};
    adapter.host().videoSender().setPacketSink(
        [](void* u, const uint8_t*, size_t len) noexcept {
            if (len > VIDEO_RTP_HEADER_BYTES) {
                static_cast<std::atomic<uint64_t>*>(u)->fetch_add(1U, std::memory_order_relaxed);
            }
        },
        &videoPkts);
    adapter.host().audioSender().setPacketSink(
        [](void* u, const uint8_t*, size_t len) noexcept {
            if (len > AUDIO_RTP_HEADER_BYTES) {
                static_cast<std::atomic<uint64_t>*>(u)->fetch_add(1U, std::memory_order_relaxed);
            }
        },
        &audioPkts);

    // Launch via router (in-process HTTPS path) + negotiate RTSP ANNOUNCE + PLAY.
    std::string testRiKeyHex;
    testRiKeyHex.reserve(32U);
    for (size_t i = 0U; i < 16U; ++i) {
        static constexpr char HEX[] = "0123456789ABCDEF";
        const auto byte = static_cast<uint8_t>(i * 0x11U);
        testRiKeyHex.push_back(HEX[byte >> 4U]);
        testRiKeyHex.push_back(HEX[byte & 0x0FU]);
    }
    GsHttpRequest launchReq;
    launchReq.path = "/launch";
    launchReq.remoteIp = "127.0.0.1";
    launchReq.query = {{"appid", "1"},
                       {"mode", "1280x720x60"},
                       {"rikey", testRiKeyHex},
                       {"rikeyid", "7"},
                       {"surroundAudioInfo", "196610"}};
    const GsHttpResponse launchResp =
        adapter.host().httpRouter().handleHttps(launchReq, paired->certFingerprintSha256);
    EXPECT_EQ(launchResp.statusCode, 200);

    const std::string annReply =
        adapter.host().rtspHandler().handleRequest("ANNOUNCE streamid=control/13/0 RTSP/1.0\r\n"
                                                   "CSeq: 1\r\n"
                                                   "Content-type: application/sdp\r\n\r\n"
                                                   "a=x-nv-video[0].clientViewportWd:1280\r\n"
                                                   "a=x-nv-video[0].clientViewportHt:720\r\n"
                                                   "a=x-nv-video[0].maxFPS:60\r\n"
                                                   "a=x-nv-vqos[0].bitStreamFormat:0\r\n"
                                                   "a=x-ml-video.configuredBitrateKbps:15000\r\n"
                                                   "a=x-nv-audio.surround.numChannels:2\r\n"
                                                   "a=x-ss-general.encryptionEnabled:1\r\n");
    EXPECT(annReply.find("200 OK") != std::string::npos);
    const std::string playReply = adapter.host().rtspHandler().handleRequest(
        "PLAY streamid=video/0/0 RTSP/1.0\r\nCSeq: 2\r\n\r\n");
    EXPECT(playReply.find("200 OK") != std::string::npos);

    // Exercise the live GameStreamControlServer UDP loop on ThreadRole::GameStreamControl.
    const uint16_t ctrlPort = adapter.host().controlPort();
    EXPECT(ctrlPort != 0U);
    netInit();
    const SOCKET cliSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    EXPECT(cliSock != INVALID_SOCKET);
    if (cliSock != INVALID_SOCKET) {
        netSetRecvTimeoutMs(cliSock, 200U);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(ctrlPort);
        ::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

        const auto sendUdp = [&](const uint8_t* data, size_t len) {
            ::sendto(cliSock, reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
                     reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        };

        // 1) ENet CONNECT command (4B header + 48B CONNECT).
        const uint32_t connectData = adapter.host().rtspHandler().setupTokens().controlConnectData;
        std::array<uint8_t, 52> conn{};
        satellite::writeBE16(conn.data() + 0, static_cast<uint16_t>(ENET_PEER_ID_UNALLOCATED |
                                                                    ENET_HEADER_FLAG_SENT_TIME));
        satellite::writeBE16(conn.data() + 2, 1U);
        conn[4] = static_cast<uint8_t>(ENET_CMD_CONNECT | ENET_CMD_FLAG_ACKNOWLEDGE);
        conn[5] = 0xFFU;
        satellite::writeBE16(conn.data() + 6, 1U);
        satellite::writeBE16(conn.data() + 8, 1U); // clientPeerId
        satellite::writeBE32(conn.data() + 44, 0x12345678U);
        satellite::writeBE32(conn.data() + 48, connectData);
        sendUdp(conn.data(), conn.size());
        EXPECT(waitUntil([&] { return adapter.host().controlSession().isEnetConnected(); }));

        // 2) Encrypted control packets wrapped in ENet SEND_UNRELIABLE frames.
        std::array<uint8_t, 16> riKey{};
        for (size_t i = 0U; i < 16U; ++i) { riKey[i] = static_cast<uint8_t>(i * 0x11U); }
        ControlCipher cliCipher;
        EXPECT(cliCipher.setKey(riKey));
        uint32_t encSeq = 1U;
        uint16_t unrelSeq = 1U;
        const auto sendEncryptedCtrl = [&](const uint8_t* plain, size_t plainLen) {
            std::array<uint8_t, 512> enc{};
            const size_t encLen = cliCipher.seal(encSeq++, 'C', ControlCipherMode::SunshineV2,
                                                 plain, plainLen, enc.data(), enc.size());
            if (encLen == 0U) return;
            std::array<uint8_t, 540> enet{};
            satellite::writeBE16(enet.data() + 0, 0U);
            enet[2] = ENET_CMD_SEND_UNRELIABLE;
            enet[3] = CTRL_CHANNEL_GENERIC;
            satellite::writeBE16(enet.data() + 4, 1U);
            satellite::writeBE16(enet.data() + 6, unrelSeq++);
            satellite::writeBE16(enet.data() + 8, static_cast<uint16_t>(encLen));
            std::memcpy(enet.data() + 10, enc.data(), encLen);
            sendUdp(enet.data(), 10U + encLen);
        };

        const auto sendInput = [&](uint32_t inputType, const uint8_t* body, size_t bodyLen) {
            std::array<uint8_t, 128> pkt{};
            const size_t dataSize = 4U + bodyLen;
            satellite::writeLE16(pkt.data() + 0, PKT_INPUT_DATA);
            satellite::writeLE16(pkt.data() + 2, static_cast<uint16_t>(4U + dataSize));
            satellite::writeBE32(pkt.data() + 4, static_cast<uint32_t>(dataSize));
            satellite::writeLE32(pkt.data() + 8, inputType);
            if (bodyLen > 0U) { std::memcpy(pkt.data() + 12, body, bodyLen); }
            sendEncryptedCtrl(pkt.data(), 12U + bodyLen);
        };

        // Controller arrival + gamepad + KBM + mouse + clipboard + periodic ping + FEC status.
        std::array<uint8_t, 8> arrival{};
        arrival[0] = 0U;
        arrival[1] = 2U;
        arrival[2] = 0x40U;
        sendInput(INPUT_CONTROLLER_ARRIVAL, arrival.data(), arrival.size());

        std::array<uint8_t, 26> padBody{};
        satellite::writeLE16(padBody.data() + 4, 1U);
        satellite::writeLE16(padBody.data() + 8, 0x1001U);
        sendInput(INPUT_CONTROLLER_MULTI, padBody.data(), padBody.size());

        std::array<uint8_t, 4> keyBody{0U, 0x20U, 0U, 0U};
        sendInput(INPUT_KEYBOARD_DOWN, keyBody.data(), keyBody.size());

        const std::array<uint8_t, 2> textBody{'g', 's'};
        sendInput(INPUT_UTF8_TEXT, textBody.data(), textBody.size());

        std::array<uint8_t, 4> relBody{};
        satellite::writeBE16(relBody.data() + 0, 5U);
        satellite::writeBE16(relBody.data() + 2, static_cast<uint16_t>(int16_t{-3}));
        sendInput(INPUT_MOUSE_MOVE_REL, relBody.data(), relBody.size());

        const std::array<uint8_t, 4> clipBody{'t', 'e', 's', 't'};
        sendInput(INPUT_CLIPBOARD_SET, clipBody.data(), clipBody.size());

        std::array<uint8_t, 4> pingPkt{};
        satellite::writeLE16(pingPkt.data() + 0, PKT_PERIODIC_PING);
        satellite::writeLE16(pingPkt.data() + 2, 0U);
        sendEncryptedCtrl(pingPkt.data(), pingPkt.size());

        std::array<uint8_t, 25> fecPkt{};
        satellite::writeLE16(fecPkt.data() + 0, PKT_FRAME_FEC_STATUS);
        satellite::writeLE16(fecPkt.data() + 2, 21U);
        satellite::writeLE32(fecPkt.data() + 4, 1U);
        satellite::writeLE16(fecPkt.data() + 14, 10U);
        satellite::writeLE16(fecPkt.data() + 18, 10U);
        sendEncryptedCtrl(fecPkt.data(), fecPkt.size());

        // Exercise concurrent MPSC outbound feedback + wake pipe.
        EXPECT(adapter.host().pushRumble(RumbleFeedback{0U, 10000U, 5000U}));
        EXPECT(adapter.host().pushRgbLed(RgbLedFeedback{0U, 10U, 20U, 30U}));
        EXPECT(adapter.host().pushPlayerLeds(PlayerLedsFeedback{0U, 0x03U}));

        EXPECT(waitUntil([&] {
            return adapter.host().controlSession().pingCount() >= 1U &&
                   videoPkts.load(std::memory_order_relaxed) >= 2U &&
                   audioPkts.load(std::memory_order_relaxed) >= 4U;
        }));
        closesocket(cliSock);
    }

    adapter.host().videoSender().setPacketSink(nullptr, nullptr);
    adapter.host().audioSender().setPacketSink(nullptr, nullptr);
    adapter.stop();
    host.screen.stop();
}

void checkTheGameStreamLaw(const lockstats::Snapshot& snap) {
    expectTheRoleTakesNoLock(snap, ThreadRole::GameStreamControl, "gamestream law",
                             "gamestream law: the GameStream control loop takes no lock");
}

#ifdef __APPLE__
void runTheMacPicturePipeline() {
    using namespace satellite::screen;
    struct CountingSink final : IPictureSink {
        std::atomic<uint32_t> frames{0};
        std::atomic<uint32_t> nextFrame{1};

        std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
            uint32_t f = nextFrame.load(std::memory_order_acquire);
            if (f > 1 && !fresh) return std::nullopt;
            if (!nextFrame.compare_exchange_strong(f, f + 1, std::memory_order_acq_rel)) {
                return std::nullopt;
            }
            PictureOrder order;
            order.kind = f == 1 ? PictureOrderKind::Keyframe : PictureOrderKind::Next;
            order.frame = f;
            order.refFrame = f > 1 ? f - 1 : 0;
            order.bitsPerSecond = 8'000'000ULL;
            order.targetBytes = 16'000;
            order.maxBytes = 120'000;
            return order;
        }
        void onPicture(const EncodedPicture& pic) noexcept override {
            if (!pic.annexB.empty()) frames.fetch_add(1, std::memory_order_release);
        }
        void onCannot() noexcept override {}
        void onLeftOut() noexcept override {}
        void onBlocked(bool) noexcept override {}
        void onFailed(PictureStage, int64_t) noexcept override {}
    };

    TEST("mac picture law: MacPicturePort encodes live VideoToolbox frames on ScreenPicture role "
         "with zero locks");
    MacPicturePort port(MacPictureSource::Pattern, MacEncoderMode::HardwarePreferred);
    CountingSink sink;

    PictureStart start;
    start.video.codec = VideoCodec::H264;
    start.video.width = 640;
    start.video.height = 360;
    start.video.fps = 60;
    start.bitsPerSecond = 8'000'000ULL;
    start.maxFrameBytes = 120'000;

    const PictureStartResult res = port.start(start, sink);
    EXPECT(res.started);
    if (res.started) {
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (sink.frames.load(std::memory_order_acquire) < 12 && Clock::now() < deadline) {
            port.orderChanged();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        port.stop();
        EXPECT(sink.frames.load(std::memory_order_acquire) >= 12);
    }
}

void runTheMacSoundPipeline() {
    using namespace satellite::screen;
    struct CountingSoundSink final : ISoundSink {
        std::atomic<uint32_t> blocks{0};
        void onSound(PcSoundBlock, std::chrono::steady_clock::time_point) noexcept override {
            blocks.fetch_add(1, std::memory_order_release);
        }
        void onSoundFailed(int64_t) noexcept override {}
    };

    TEST("mac sound law: MacSoundPort probes and runs cleanly without locking AudioWorker");
    MacSoundPort systemProbe(MacSoundSource::System);
    (void)systemProbe.support();

    // Use the deterministic pattern source so headless CI runners never block on a
    // CoreAudio Process Tap TCC dialog while still exercising the live AudioWorker
    // SPSC ring, MacSoundResampler, and ISoundSink::onSound path.
    MacSoundPort sound(MacSoundSource::Pattern);
    sound.setChangeCallback([] {});
    (void)sound.support();
    CountingSoundSink sink;
    SoundStart start;
    start.strategy = SoundStrategy::LoopbackShared;
    const SoundStartResult res = sound.start(start, sink);
    EXPECT(res.started);
    if (res.started) {
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (sink.blocks.load(std::memory_order_acquire) < 12U && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        sound.stop();
        EXPECT(sink.blocks.load(std::memory_order_acquire) >= 12U);
    }
}
#endif

#ifdef __linux__
void runTheLinuxScreenPorts() {
    using namespace satellite::screen;
    using namespace satellite::screen::linuxos;
    struct NullPictureSink final : IPictureSink {
        std::optional<PictureOrder> takeOrder(bool) noexcept override { return std::nullopt; }
        void onPicture(const EncodedPicture&) noexcept override {}
        void onCannot() noexcept override {}
        void onLeftOut() noexcept override {}
        void onBlocked(bool) noexcept override {}
        void onFailed(PictureStage, int64_t) noexcept override {}
    };
    struct NullSoundSink final : ISoundSink {
        void onSound(PcSoundBlock, std::chrono::steady_clock::time_point) noexcept override {}
        void onSoundFailed(int64_t) noexcept override {}
    };

    TEST("linux screen law: LinuxPicturePort and LinuxSoundPort probe and run without violating "
         "ScreenPicture or AudioWorker lock laws");
    LinuxPicturePort picture([] { return std::string{}; }, [](const std::string&) {});
    picture.setChangeCallback([] {});
    (void)picture.support();
    NullPictureSink picSink;
    PictureStart picStart;
    picStart.video.codec = VideoCodec::H264;
    picStart.video.width = 640;
    picStart.video.height = 360;
    picStart.video.fps = 30;
    if (picture.start(picStart, picSink).started) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        picture.stop();
    }

    LinuxSoundPort sound;
    sound.setChangeCallback([] {});
    (void)sound.support();
    NullSoundSink sndSink;
    if (sound.start(sndSink).started) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        sound.stop();
    }
}
#endif

#ifdef _WIN32
void runTheWindowsScreenPorts() {
    using namespace satellite::screen;
    using namespace satellite::screen::win;
    struct NullPictureSink final : IPictureSink {
        std::optional<PictureOrder> takeOrder(bool) noexcept override { return std::nullopt; }
        void onPicture(const EncodedPicture&) noexcept override {}
        void onCannot() noexcept override {}
        void onLeftOut() noexcept override {}
        void onBlocked(bool) noexcept override {}
        void onFailed(PictureStage, int64_t) noexcept override {}
    };
    struct NullSoundSink final : ISoundSink {
        void onSound(PcSoundBlock, std::chrono::steady_clock::time_point) noexcept override {}
        void onSoundFailed(int64_t) noexcept override {}
    };

    TEST("windows picture law: unified WinPictureSupportAdapter + WinDisplayCaptureHub + "
         "WinEncodePipeline probe and run without locking ScreenPicture");
    NullPictureSink picSink;
    WinPictureSupportAdapter supportAdapter(nullptr, nullptr);
    supportAdapter.setChangeCallback([] {});
    (void)supportAdapter.support();
    (void)probeWindowsEncodeAdapters();

    WinDisplayCaptureHub hub;
    DisplayCaptureHubStart hubSpec;
    hubSpec.sourceId = "primary";
    hubSpec.cursorChannel = true;
    std::string hubErr;
    if (hub.start(hubSpec, hubErr)) {
        WinEncodePipeline pipe;
        EncodePipelineStart pipeSpec;
        pipeSpec.video.codec = VideoCodec::H264;
        pipeSpec.video.width = 640U;
        pipeSpec.video.height = 360U;
        pipeSpec.video.fps = 30U;
        pipeSpec.video.cursorChannel = true;
        std::string pipeErr;
        if (pipe.start(hub, pipeSpec, picSink, pipeErr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            pipe.stop();
        }
        hub.stop();
    }

    TEST("windows sound law: WasapiSoundPort probes and runs without locking AudioWorker");
    NullSoundSink sndSink;
    WasapiSoundPort sound;
    sound.setChangeCallback([] {});
    (void)sound.support();
    if (sound.start(sndSink).started) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        sound.stop();
    }
}
#endif

void checkTheClientTxLaw(const lockstats::Snapshot& snap) {
    expectTheRoleTakesNoLock(snap, ThreadRole::ClientTx, "client tx law",
                             "client tx law: the outbound UDP TX thread takes no lock");
}

void checkTheAudioWorkerLaw(const lockstats::Snapshot& snap) {
    expectTheRoleTakesNoLock(snap, ThreadRole::AudioWorker, "audio worker law",
                             "audio worker law: speaker/haptic encode and rumble reduction take no "
                             "lock");
}

void checkTheMicLaw(const lockstats::Snapshot& snap, const RoleCalls& mic) {
    expectTheRoleTakesNoLock(snap, ThreadRole::Mic, "mic law",
                             "mic law: the mic worker takes no lock");
    TEST("mic law: the mic worker submitted the decoded audio, and no other thread did");
    EXPECT(mic.by(ThreadRole::Mic) > 0);
    EXPECT_EQ(mic.total(), mic.by(ThreadRole::Mic));
}

void checkTheScreenLaw(const lockstats::Snapshot& snap) {
    expectTheRoleTakesNoLock(snap, ThreadRole::ScreenSend, "screen law",
                             "screen law: the thread that sends the picture takes no lock");
    expectTheRoleTakesNoLock(snap, ThreadRole::ScreenReceive, "screen law",
                             "screen law: the thread that hears the viewers takes no lock");
    expectTheRoleTakesNoLock(snap, ThreadRole::ScreenPicture, "screen law",
                             "screen law: the Windows picture pipeline thread takes no lock");
    TEST("screen law: the state is changed by routes and by the worker, under one lock");
    const lockstats::LockStats* state = snap.find("screen.state");
    EXPECT(state != nullptr && state->role(ThreadRole::HttpClient).acquisitions > 0);
    EXPECT(state != nullptr && state->role(ThreadRole::ScreenWorker).acquisitions > 0);
    TEST("screen law: every call on a port was made, where the blocking law sees what it holds");
    EXPECT(regionHits(snap, "screen.port") > 0);
    TEST("screen law: screenPortFromConfig and screenAllowedFromConfig take no config lock on "
         "ScreenWorker");
    const lockstats::LockStats* configSnap = snap.find("config.snapshot");
    EXPECT(configSnap == nullptr || !configSnap->role(ThreadRole::ScreenWorker).touched());

    TEST("screen law: library.cache is a leaf lock touched only by Background and HttpClient");
    const lockstats::LockStats* libCache = snap.find("library.cache");
    EXPECT(libCache != nullptr && libCache->role(ThreadRole::Background).acquisitions > 0);
    EXPECT(libCache != nullptr && libCache->role(ThreadRole::HttpClient).acquisitions > 0);
    EXPECT(libCache != nullptr && !libCache->role(ThreadRole::Receive).touched());
    EXPECT(libCache != nullptr && !libCache->role(ThreadRole::ScreenSend).touched());
    EXPECT(libCache != nullptr && !libCache->role(ThreadRole::ScreenReceive).touched());
    EXPECT(libCache != nullptr && !libCache->role(ThreadRole::ScreenPicture).touched());

    TEST("screen law: no thread used what one of the lane's threads owns");
    EXPECT_EQ(satellite::foreignRoleUses.load(), uint64_t{0});
    TEST("screen law: a use from another role is counted");
    satellite::RoleOwned<int, ThreadRole::ScreenSend> owned(std::in_place, 1);
    owned.get() = 2;
    EXPECT_EQ(satellite::foreignRoleUses.load(), uint64_t{1});
}

void checkTheCastLaw(const lockstats::Snapshot& snap) {
    TEST("cast law: the thread that leads the pictures on TVs waits in one place, where the "
         "blocking law sees what it holds");
    EXPECT(regionHits(snap, "cast.wait") > 0);
    TEST("cast law: the screen's worker and that thread leave word for each other under one "
         "lock, and no route waits for it");
    const lockstats::LockStats* words = snap.find("cast.control");
    EXPECT(words != nullptr && words->role(ThreadRole::ScreenWorker).acquisitions > 0);
    EXPECT(words != nullptr && words->role(ThreadRole::CastControl).acquisitions > 0);
    EXPECT(words != nullptr && !words->role(ThreadRole::HttpClient).touched());
    TEST("cast law: cast.media is a leaf lock untouched by hot threads and routes");
    const lockstats::LockStats* mediaLock = snap.find("cast.media");
    EXPECT(mediaLock != nullptr && mediaLock->role(ThreadRole::ScreenWorker).acquisitions > 0);
    EXPECT(mediaLock != nullptr && mediaLock->role(ThreadRole::CastControl).acquisitions > 0);
    EXPECT(mediaLock != nullptr && !mediaLock->role(ThreadRole::ScreenSend).touched());
    EXPECT(mediaLock != nullptr && !mediaLock->role(ThreadRole::ScreenReceive).touched());
    EXPECT(mediaLock != nullptr && !mediaLock->role(ThreadRole::HttpClient).touched());
}

#ifdef _WIN32
void checkTheTrayLaw() {
    TEST("tray law: the Gui role made every Shell_NotifyIconW call, and no other thread did");
    EXPECT(g_trayShell.roles.by(ThreadRole::Gui) > 0);
    EXPECT_EQ(g_trayShell.roles.total(), g_trayShell.roles.by(ThreadRole::Gui));
    TEST("tray law: the run added the icon, retitled it, raised balloons and removed it");
    EXPECT(g_trayShell.adds.load() >= 1);
    EXPECT(g_trayShell.tooltips.load() >= 2);
    EXPECT(g_trayShell.balloons.load() >= TRAY_POSTS);
    EXPECT(g_trayShell.deletes.load() >= 1);
}
#endif

double micros(uint64_t nanos) { return static_cast<double>(nanos) / NANOS_PER_MICRO; }

void report(const lockstats::Snapshot& snap) {
    std::cout << "  lock stats (role: acquisitions, contended, failed tries, max wait us, p99 "
                 "wait us, max hold us)\n";
    std::cout << std::fixed << std::setprecision(1);
    for (const lockstats::LockStats& lock : snap.locks) {
        for (size_t r = 0; r < THREAD_ROLE_COUNT; ++r) {
            const lockstats::RoleStats& stats = lock.roles[r];
            if (!stats.touched()) continue;
            std::cout << "    " << lock.name << " / " << threadRoleName(static_cast<ThreadRole>(r))
                      << ": " << stats.acquisitions << ", " << stats.contended << ", "
                      << stats.tryFailures << ", " << micros(stats.waitMaxNs) << ", "
                      << micros(lockstats::histogramPercentileNs(stats.waitHistogram, 0.99)) << ", "
                      << micros(stats.holdMaxNs) << "\n";
        }
    }
    std::cout << "  nesting edges:";
    for (const lockstats::NamePair& edge : snap.edges) {
        std::cout << " (" << edge.first << " -> " << edge.second << ")";
    }
    std::cout << "\n  blocking regions:";
    for (const lockstats::NamePair& pair : snap.blocking) {
        std::cout << " (" << pair.first << " under " << pair.second << ")";
    }
    std::cout << "\n  regions reached:";
    for (const lockstats::RegionHit& hit : snap.regions) {
        std::cout << " " << hit.region << " x" << hit.hits;
    }
    std::cout << "\n";
}

} // namespace

#ifdef _WIN32

HANDLE openVigemBus() {
    checkDriver("vigem openVigemBus");
    return CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

bool pluginTarget(HANDLE, ULONG) {
    checkDriver("vigem pluginTarget");
    std::this_thread::sleep_for(PLUG_TIME);
    return true;
}

bool pluginTargetDS4(HANDLE, ULONG) {
    checkDriver("vigem pluginTargetDS4");
    std::this_thread::sleep_for(PLUG_TIME);
    return true;
}

bool unplugTarget(HANDLE, ULONG) {
    checkDriver("vigem unplugTarget");
    return true;
}

bool submitXusbSync(HANDLE, ULONG, XUSB_SUBMIT_REPORT&, HANDLE, const void*) { return true; }

bool submitDs4Sync(HANDLE, ULONG, DS4_SUBMIT_REPORT&, HANDLE, const DS4_REPORT&) { return true; }

bool submitDs4ExSync(HANDLE, ULONG, DS4_SUBMIT_REPORT_EX&, HANDLE, const DS4_REPORT_EX&) {
    return true;
}

bool waitNextXusbNotification(HANDLE, ULONG, HANDLE cancel, XUSB_REQUEST_NOTIFICATION&) {
    WaitForSingleObject(cancel, INFINITE);
    return false;
}

bool waitNextDS4Notification(HANDLE, ULONG, HANDLE cancel, DS4_REQUEST_NOTIFICATION&) {
    WaitForSingleObject(cancel, INFINITE);
    return false;
}

#endif

int main() {
    return satellite::test::runMain("test_lock_laws", []() -> int {
        if (sodium_init() < 0) {
            std::cerr << "sodium_init failed\n";
            return 1;
        }
        ConfigSandbox sandbox;
        if (!sandbox.ready()) {
            std::cerr
                << "configPath() could not be pointed at a sandbox directory; refusing to run "
                   "anything that saves the config\n";
            return 1;
        }

        lockstats::reset();
        TEST("logger law: the log writer starts");
        EXPECT(logWriter().start(std::make_unique<DiscardingLogSink>()));
        LifecycleWatch watch;
        WorkerCalls calls;
#ifdef _WIN32
        timeBeginPeriod(1);
#endif
        runTheServiceOnTheMockBackend(watch, sandbox, calls);
        runTheScreen();
        runTheCastSender();
        runTheGameStream();
#ifdef __APPLE__
        runTheMacPicturePipeline();
        runTheMacSoundPipeline();
#endif
#ifdef __linux__
        runTheLinuxScreenPorts();
#endif
#ifdef _WIN32
        runTheServiceOnTheWindowsBackends(watch);
        runTheWindowsScreenPorts();
        runTheTrayOnItsGuiThread();
        timeEndPeriod(1);
#endif
        g_configStore.reset();
        TEST("screen settings: null config store falls back safely");
        EXPECT(!screenAllowedFromConfig());
        EXPECT_EQ(screenPortFromConfig(), static_cast<uint16_t>(DEFAULT_SCREEN_PORT));
        logWriter().stop();
        const lockstats::Snapshot snap = lockstats::snapshot();
        report(snap);

        TEST("stats: nothing overflowed the registry");
        EXPECT_EQ(snap.overflows, 0u);
        checkTheReceiveLaw(snap);
        checkTheLifecycleLaw(watch, snap);
        checkTheBlockingLaw(snap);
        checkTheOrderLaw(snap);
        checkTheDashboardLaw(snap);
        checkTheLoggerLaw(snap);
        checkThePointerLaw(snap, calls);
        checkTheMicLaw(snap, calls.mic);
        checkTheAudioWorkerLaw(snap);
        checkTheClientTxLaw(snap);
        checkTheScreenLaw(snap);
        checkTheCastLaw(snap);
        checkTheGameStreamLaw(snap);
#ifdef _WIN32
        checkTheTrayLaw();
#endif
        return 0;
    });
}
