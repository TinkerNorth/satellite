// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/file_notice.h"
#include "core/own_file_policy.h"
#include "core/ports.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/screen_types.h"
#include "core/tracked_mutex.h"
#include "core/types.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// The settings as they were found.
struct LoadedConfig {
    Config config; // the defaults, where there was nothing to start from
    satellite::StartFrom from = satellite::StartFrom::Nothing;
    satellite::FileState file = satellite::FileState::Absent;
    // Whether they may be saved: not over a file that is there and cannot be read.
    bool isSettled = false;
    // Whether `config` has to be: it has more than the file.
    bool isToBeSaved = false;
    std::string path; // the file, or where the damaged one is now

    // Without, nobody knows which devices are paired, or what was switched off.
    bool isKnown() const noexcept { return isSettled || from != satellite::StartFrom::Nothing; }
    std::optional<satellite::FileNotice> notice() const;
};

class ConfigStore {
  public:
    using Load = std::function<LoadedConfig()>;
    using Persist = std::function<bool(const Config&)>;
    using ChangeCallback = std::function<void()>;
    using TakenOverCallback = std::function<void(const Config& before)>;

    // Settings that are given, as a test has them.
    ConfigStore(Config initial, Persist persist, ILogPort* log = nullptr);
    // Settings that `load` finds. Where it cannot read them it is asked again, for a moment here
    // and then for as long as it takes, and nothing is saved before it has read them. What was
    // changed in the meantime goes on top.
    ConfigStore(const Load& load, Persist persist, ILogPort* log = nullptr);
    ~ConfigStore();

    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;

    std::shared_ptr<const Config> current() const;
    std::shared_ptr<const Config> update(const std::function<bool(Config&)>& mutate);

    // Optional observer invoked outside ConfigStore's locks after a mutation
    // publishes a new snapshot. Set once at startup. The saver's thread does not
    // invoke the one before it any more once this returns.
    void setChangeCallback(ChangeCallback cb);

    // Whether there are settings to go by. Until then current() has the defaults.
    bool isKnown() const noexcept { return isKnown_.load(std::memory_order_acquire); }
    // What whoever sits at the PC has to know of the settings' file. When that changes, the change
    // callback is invoked as well.
    std::vector<satellite::FileNotice> notices() const;
    // Invoked after the change callback when settings have been read that are others than those in
    // use, which `before` has, or are the first that are known. On the saver's thread, and not any
    // more once another is set.
    void setTakenOverCallback(TakenOverCallback cb);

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
    using Writer = std::unique_lock<TrackedMutex>; // holds writeMtx_

    ConfigStore(const LoadedConfig& found, Load load, Persist persist, ILogPort* log);
    void saverLoop();
    bool takeOver(Writer& writer);
    bool save(Writer& writer, uint32_t failuresBefore);
    void callBack(Writer& writer, const std::shared_ptr<const Config>& takenOverFrom);
    void publish(const std::shared_ptr<const Config>& next);
    bool tell(const std::optional<satellite::FileNotice>& notice);
    void publishHotFields(const Config& cfg) noexcept;

    const Load load_; // none where the settings were given
    const Persist persist_;
    ILogPort* const log_;

    mutable TrackedMutex snapshotMtx_{"config.snapshot"};
    std::shared_ptr<const Config> snapshot_;
    std::vector<satellite::FileNotice> notices_;

    TrackedMutex writeMtx_{"config.write"};
    std::condition_variable_any changed_;
    uint64_t generation_ = 0;
    uint64_t persistedGeneration_ = 0;
    int flushWaiters_ = 0;
    bool stopping_ = false;
    bool saverRunning_ = false;
    bool isCallingBack_ = false;
    // What the file had when it was last read or saved, and whether nobody else can have written
    // it since.
    std::shared_ptr<const Config> inFile_;
    bool isSettled_ = true;
    bool wasRead_ = true;
    std::string path_;
    std::thread saver_;

    std::atomic<bool> isKnown_{true};
    std::atomic<bool> audioMic_{true};
    std::atomic<bool> audioSpeaker_{true};
    std::atomic<bool> audioHaptics_{true};
    std::atomic<bool> allowMouseControl_{false};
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
    std::atomic<bool> allowReversePairingWhenWindowClosed_{true};
    ChangeCallback onChanged_;
    TakenOverCallback onTakenOver_;
};
