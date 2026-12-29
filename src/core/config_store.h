// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/ports.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/screen_director.h"
#include "core/tracked_mutex.h"
#include "core/types.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

class ConfigStore {
  public:
    using Persist = std::function<bool(const Config&)>;
    using ChangeCallback = std::function<void()>;

    ConfigStore(Config initial, Persist persist, ILogPort* log = nullptr);
    ~ConfigStore();

    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;

    std::shared_ptr<const Config> current() const;
    std::shared_ptr<const Config> update(const std::function<bool(Config&)>& mutate);

    // Optional observer invoked outside ConfigStore's locks after a mutation
    // publishes a new snapshot. Set once at startup.
    void setChangeCallback(ChangeCallback cb);

    ControllerAudioPolicy audioPolicy() const noexcept;
    bool allowMouseControl() const noexcept;
    bool allowKeyboardControl() const noexcept;
    bool allowClipboardSync() const noexcept;
    bool allowRemoteSleep() const noexcept;
    bool discoverLocalGames() const noexcept;
    bool gamestreamHost() const noexcept;
    uint16_t gamestreamHttpPort() const noexcept;
    bool gamestreamAllowDoubleRefresh() const noexcept;
    bool allowScreen() const noexcept;
    int udpPort() const noexcept;
    uint16_t screenPort() const noexcept;
    satellite::screen::DisplayStrategy screenDisplayStrategy() const noexcept;
    bool screenMatchClientMode() const noexcept;
    satellite::screen::RefreshMultiplier screenRefreshMultiplier() const noexcept;
    bool screenBlankPhysicalMonitors() const noexcept;
    satellite::screen::HdrMode screenHdrMode() const noexcept;
    satellite::screen::SoundStrategy screenSoundStrategy() const noexcept;
    satellite::screen::OnGameExit screenOnGameExit() const noexcept;
    satellite::screen::SessionModeKind screenSessionMode() const noexcept;
    std::string screenPhysicalDisplayId() const;
    uint32_t maxVirtualDisplays() const noexcept;
    bool autoApproveGuestGamepad() const noexcept;
    bool allowReversePairingWhenWindowClosed() const noexcept;

    bool flush(std::chrono::milliseconds deadline);
    void stop();

  private:
    void saverLoop();
    void publishHotFields(const Config& cfg) noexcept;

    const Persist persist_;
    ILogPort* const log_;

    mutable TrackedMutex snapshotMtx_{"config.snapshot"};
    std::shared_ptr<const Config> snapshot_;

    TrackedMutex writeMtx_{"config.write"};
    std::condition_variable_any changed_;
    uint64_t generation_ = 0;
    uint64_t persistedGeneration_ = 0;
    int flushWaiters_ = 0;
    bool stopping_ = false;
    bool saverRunning_ = false;
    std::thread saver_;

    std::atomic<bool> audioMic_{true};
    std::atomic<bool> audioSpeaker_{true};
    std::atomic<bool> audioHaptics_{true};
    std::atomic<bool> allowMouseControl_{true};
    std::atomic<bool> allowKeyboardControl_{false};
    std::atomic<bool> allowClipboardSync_{false};
    std::atomic<bool> allowRemoteSleep_{false};
    std::atomic<bool> discoverLocalGames_{true};
    std::atomic<bool> gamestreamHost_{false};
    std::atomic<uint16_t> gamestreamHttpPort_{47989};
    std::atomic<bool> gamestreamAllowDoubleRefresh_{true};
    std::atomic<bool> allowScreen_{false};
    std::atomic<int> udpPort_{DEFAULT_UDP_PORT};
    std::atomic<uint16_t> screenPort_{static_cast<uint16_t>(DEFAULT_SCREEN_PORT)};
    std::atomic<satellite::screen::DisplayStrategy> screenDisplayStrategy_{
        satellite::screen::DisplayStrategy::Auto};
    std::atomic<bool> screenMatchClientMode_{true};
    std::atomic<satellite::screen::RefreshMultiplier> screenRefreshMultiplier_{
        satellite::screen::RefreshMultiplier::X2};
    std::atomic<bool> screenBlankPhysicalMonitors_{false};
    std::atomic<satellite::screen::HdrMode> screenHdrMode_{satellite::screen::HdrMode::Auto};
    std::atomic<satellite::screen::SoundStrategy> screenSoundStrategy_{
        satellite::screen::SoundStrategy::Auto};
    std::atomic<satellite::screen::OnGameExit> screenOnGameExit_{
        satellite::screen::OnGameExit::Desktop};
    std::atomic<satellite::screen::SessionModeKind> screenSessionMode_{
        satellite::screen::SessionModeKind::Auto};
    // Lock-free seqlock buffer (128 bytes) for screenPhysicalDisplayId so ScreenWorker
    // and GameStream never acquire config.snapshot to read the preferred display ID.
    static constexpr size_t PHYSICAL_DISPLAY_ID_WORDS = 16;
    static constexpr size_t PHYSICAL_DISPLAY_ID_MAX_BYTES =
        PHYSICAL_DISPLAY_ID_WORDS * sizeof(uint64_t);
    std::atomic<uint32_t> physicalDisplayIdSeq_{0};
    std::atomic<uint32_t> physicalDisplayIdLen_{0};
    std::array<std::atomic<uint64_t>, PHYSICAL_DISPLAY_ID_WORDS> physicalDisplayIdWords_{};
    std::atomic<uint32_t> maxVirtualDisplays_{4};
    std::atomic<bool> autoApproveGuestGamepad_{true};
    std::atomic<bool> allowReversePairingWhenWindowClosed_{false};
    ChangeCallback onChanged_;
};
