// SPDX-License-Identifier: LGPL-3.0-or-later

// Event-driven Windows WASAPI loopback capture of the default render device,
// ignoring Satellite's own HIDMaestro virtual controller endpoints, following
// default-device hot-switches and delivering 48 kHz stereo 5 ms PcSoundBlocks.
#pragma once

#include "core/ports.h"
#include "core/screen/sound_port.h"
#include "platform/windows/screen/win_pcm_convert.h"

#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace satellite::screen {

struct WinSoundProbeInfo {
    SoundReason reason = SoundReason::NoOutput;
    int64_t code = 0;
    std::string detail;
    // Device friendly name for the dashboard / Check now only; never logged.
    std::string outputName;
    WinPcmFormat format{};
    bool formatValid = false;
    bool skippedVirtualEndpoint = false;
    bool dedicatedVirtualSinkPresent = false;
    double periodMs = 5.0;
};

class WasapiSoundPort final : public ISoundPort {
  public:
    explicit WasapiSoundPort(ILogPort* log = nullptr) noexcept;
    ~WasapiSoundPort() override;
    WasapiSoundPort(const WasapiSoundPort&) = delete;
    WasapiSoundPort& operator=(const WasapiSoundPort&) = delete;

    SoundSupport support() override;
    SoundStartResult start(ISoundSink& sink) override;
    SoundStartResult start(const SoundStart& what, ISoundSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;

    // Last probe snapshot (friendly name + mix format) for local operator checks.
    WinSoundProbeInfo probeInfo() const;

    // Called from the IMMNotificationClient implementation.
    void onEndpointNotification(bool defaultOrFormatChanged, LPCWSTR deviceId = nullptr,
                                bool isDefaultDeviceEvent = false);

  private:
    struct StartHandshake {
        std::mutex mtx;
        std::condition_variable cv;
        bool ready = false;
        SoundStartResult result;
    };

    void recoverJournal();
    void startNotifyWatcher();
    void stopNotifyWatcher();
    void stopCapture();
    void notifyWatcherLoop();
    void captureLoop(const SoundStart& what, ISoundSink& sink,
                     const std::shared_ptr<StartHandshake>& handshake);
    void noteOnce(bool& logged, LogLevel level, const std::string& message);

    ILogPort* log_ = nullptr;

    mutable std::mutex callbackMtx_;
    std::function<void()> onChanged_;

    mutable std::mutex probeMtx_;
    WinSoundProbeInfo lastProbe_;
    std::string activeEndpointId_;

    HANDLE notifyStopEvent_ = nullptr;
    HANDLE bgTaskEvent_ = nullptr;
    std::atomic<bool> bgArmMute_{false};
    std::atomic<bool> bgUnmute_{false};
    std::atomic<bool> bgNotifyChanged_{false};
    std::atomic<uint64_t> muteArmedUs_{0ULL};
    std::atomic<bool> muteArmFailed_{false};
    std::thread notifyThread_;

    HANDLE captureStopEvent_ = nullptr;
    HANDLE reopenEvent_ = nullptr;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> recoveredJournalOnStartup_{false};
    std::atomic<bool> muteBreaksLoopback_{false};
    std::atomic<SoundStrategy> activeStrategy_{SoundStrategy::LoopbackShared};
    std::atomic<double> activePeriodMs_{5.0};
    std::thread captureThread_;
    bool eventFallbackLogged_ = false;
};

} // namespace satellite::screen
