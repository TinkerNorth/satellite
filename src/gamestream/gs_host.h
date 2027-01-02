// SPDX-License-Identifier: LGPL-3.0-or-later

// Top-level Clean-Room GameStream / Sunshine / Apollo / Vibepollo Host facade
// (`GameStreamHost`) ready for 1-call wiring into Satellite's main / ScreenService.
// Disabled by default (`gamestreamHost == false`); binds zero sockets and emits
// zero mDNS announcements until explicitly enabled.
#pragma once

#include "core/tracked_mutex.h"
#include "gamestream/gs_audio_sender.h"
#include "gamestream/gs_control_server.h"
#include "gamestream/gs_http_server.h"
#include "gamestream/gs_mdns.h"
#include "gamestream/gs_pairing.h"
#include "gamestream/gs_rtsp_server.h"
#include "gamestream/gs_trust_store.h"
#include "gamestream/gs_types.h"
#include "gamestream/gs_video_sender.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::gamestream {

struct GameStreamHostOptions {
    HostIdentity identity{};
    std::filesystem::path isolatedTrustDir; // empty -> in-memory (unit tests)
    std::string bindHost = "0.0.0.0";
    bool enableMdns = true;
    bool useEphemeralPortsForTest = false;
};

class GameStreamHost {
  public:
    GameStreamHost(GameStreamHostOptions options, IGameStreamAppCatalog* catalog,
                   IGameStreamMediaBridge* mediaBridge, IGameStreamInputBridge* inputBridge);
    ~GameStreamHost();
    GameStreamHost(const GameStreamHost&) = delete;
    GameStreamHost& operator=(const GameStreamHost&) = delete;

    // Lifecycle: `start()` initializes the isolated trust store without binding
    // network sockets unless already enabled via `setEnabled(true)`.
    bool start();
    void stop();

    // Opt-in switch (`Config::gamestreamHost`, default OFF).
    // true -> binds HTTP/HTTPS/RTSP/Video/Control/Audio and starts _nvstream._tcp mDNS.
    // false -> sends mDNS TTL=0 goodbye and closes every socket immediately.
    bool setEnabled(bool enabled);
    bool isEnabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
    bool hasActiveSession() const noexcept {
        return activeSession_.load(std::memory_order_acquire);
    }

    // Updates host identity (ports, capabilities, IP/MAC, double-refresh).
    // Safe to call while disabled before enabling, or while enabled to refresh
    // live /serverinfo metadata.
    void updateHostIdentity(HostIdentity identity);

    // Pairing windows (time-bounded, 1-guess burn + exponential backoff).
    bool openPairingWindow(std::string pin, uint32_t ttlSec = 120);
    bool openOtpPairingWindow(std::string otpPin, std::string passphrase, uint32_t ttlSec = 120);
    void closePairingWindows();

    // Isolated client & Apollo permission management.
    std::vector<PairedClient> clients() const;
    bool setClientPermissions(std::string_view uuid, uint32_t permissions);
    bool unpairClient(std::string_view uuid);

    // Hot-path media & haptics facade (zero locks, zero heap allocations).
    size_t sendVideoFrame(uint32_t frameIndex, uint32_t rtpTimestamp90k, const uint8_t* frameData,
                          size_t frameSize, bool isKeyframe,
                          uint16_t hostLatencyTenthsMs = 0U) noexcept {
        return videoSender_.sendFrame(frameIndex, rtpTimestamp90k, frameData, frameSize, isKeyframe,
                                      hostLatencyTenthsMs);
    }
    size_t sendAudioPcm5ms(const float* interleavedPcm, size_t totalSamples) noexcept {
        return audioSender_.sendPcm5ms(interleavedPcm, totalSamples);
    }
    bool pushRumble(const RumbleFeedback& fb) noexcept { return controlSession_.queueRumble(fb); }
    bool pushTriggerRumble(const TriggerRumbleFeedback& fb) noexcept {
        return controlSession_.queueTriggerRumble(fb);
    }
    bool pushMotionEventState(const MotionStateFeedback& fb) noexcept {
        return controlSession_.queueMotionEventState(fb);
    }
    bool pushRgbLed(const RgbLedFeedback& fb) noexcept { return controlSession_.queueRgbLed(fb); }
    bool pushAdaptiveTriggers(const AdaptiveTriggerFeedback& fb) noexcept {
        return controlSession_.queueAdaptiveTriggers(fb);
    }
    bool pushPlayerLeds(const PlayerLedsFeedback& fb) noexcept {
        return controlSession_.queuePlayerLeds(fb);
    }
    bool pushHdrMode(bool enabled, const HdrMetadata& meta) noexcept {
        return controlSession_.queueHdrMode(enabled, meta);
    }
    bool pushClipboardSync(std::string_view utf8) noexcept {
        return controlSession_.queueClipboardSync(utf8);
    }

    AbrLtrSnapshot abrSnapshot() const noexcept { return videoSender_.abrSnapshot(); }

    // Bound port accessors (useful when testing with ephemeral port 0).
    uint16_t httpPort() const noexcept { return httpServer_.boundHttpPort(); }
    uint16_t httpsPort() const noexcept { return httpServer_.boundHttpsPort(); }
    uint16_t rtspPort() const noexcept { return rtspServer_.boundPort(); }
    uint16_t videoPort() const noexcept { return videoSender_.boundPort(); }
    uint16_t controlPort() const noexcept { return controlServer_.boundPort(); }
    uint16_t audioPort() const noexcept { return audioSender_.boundPort(); }

    GameStreamTrustStore& trustStore() noexcept { return trustStore_; }
    GameStreamPairing& pairing() noexcept { return pairing_; }
    GameStreamHttpRouter& httpRouter() noexcept { return httpRouter_; }
    RtspSessionHandler& rtspHandler() noexcept { return rtspHandler_; }
    GameStreamVideoSender& videoSender() noexcept { return videoSender_; }
    GameStreamAudioSender& audioSender() noexcept { return audioSender_; }
    ControlSession& controlSession() noexcept { return controlSession_; }
    GameStreamControlServer& controlServer() noexcept { return controlServer_; }

  private:
    bool bindListenersLocked();
    void stopListenersUnlocked(bool hadSession);
    LaunchCallbackResult onSessionLaunched(const ActiveSessionLaunchEvent& ev);
    void onStreamReady(const RtspSessionParams& params, const RtspSetupTokens& tokens);
    void onSessionCancelled();
    void onClientUnpaired(std::string_view uuid);

    mutable TrackedMutex lifecycleMutex_{"gamestream.host"};
    TrackedMutex mediaConfigMutex_{"gamestream.media_cfg"};
    GameStreamHostOptions options_;
    IGameStreamMediaBridge* mediaBridge_ = nullptr;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> activeSession_{false};

    GameStreamTrustStore trustStore_;
    GameStreamPairing pairing_;
    GameStreamVideoSender videoSender_;
    GameStreamAudioSender audioSender_;
    ControlSession controlSession_;
    GameStreamHttpRouter httpRouter_;
    RtspSessionHandler rtspHandler_;

    GameStreamHttpServer httpServer_;
    GameStreamRtspServer rtspServer_;
    GameStreamControlServer controlServer_;
    GameStreamMdnsAdvertiser mdnsAdvertiser_;

    uint64_t sessionGen_ = 0U;
    std::string activeClientUuid_;
    LaunchRequest lastLaunch_{};
};

} // namespace satellite::gamestream
