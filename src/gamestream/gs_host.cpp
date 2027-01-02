// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_host.h"

#include "net/net_compat.h"

#include <mutex>

namespace satellite::gamestream {
namespace {

bool parseIpv4Bytes(const std::string& ipText, std::array<uint8_t, 4>& out) {
    in_addr addr{};
    if (::inet_pton(AF_INET, ipText.c_str(), &addr) != 1) { return false; }
    std::memcpy(out.data(), &addr.s_addr, 4U);
    return true;
}

} // namespace

GameStreamHost::GameStreamHost(GameStreamHostOptions options, IGameStreamAppCatalog* catalog,
                               IGameStreamMediaBridge* mediaBridge,
                               IGameStreamInputBridge* inputBridge)
    : options_(std::move(options)), mediaBridge_(mediaBridge),
      trustStore_(options_.isolatedTrustDir), pairing_(trustStore_),
      controlSession_(inputBridge, mediaBridge, &videoSender_),
      httpRouter_(options_.identity, trustStore_, pairing_, catalog, mediaBridge),
      rtspHandler_(options_.identity, mediaBridge), httpServer_(httpRouter_, trustStore_),
      rtspServer_(rtspHandler_), controlServer_(controlSession_) {
    httpRouter_.setLaunchCallback(
        [this](const ActiveSessionLaunchEvent& ev) { return onSessionLaunched(ev); });
    httpRouter_.setCancelCallback([this] { onSessionCancelled(); });
    httpRouter_.setUnpairCallback([this](std::string_view uuid) { onClientUnpaired(uuid); });
    rtspHandler_.setStreamReadyCallback(
        [this](const RtspSessionParams& params, const RtspSetupTokens& tokens) {
            onStreamReady(params, tokens);
        });
}

GameStreamHost::~GameStreamHost() { stop(); }

bool GameStreamHost::start() {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    if (!trustStore_.initialize()) { return false; }
    if (enabled_.load(std::memory_order_acquire)) { return bindListenersLocked(); }
    return true;
}

void GameStreamHost::stop() {
    bool hadSession = false;
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        enabled_.store(false, std::memory_order_release);
        hadSession = activeSession_.exchange(false, std::memory_order_acq_rel);
        activeClientUuid_.clear();
        lastLaunch_ = LaunchRequest{};
        ++sessionGen_;
    }
    // Perform all media teardown & network thread joins strictly outside lifecycleMutex_.
    stopListenersUnlocked(hadSession);
}

bool GameStreamHost::setEnabled(bool enabled) {
    if (!enabled) {
        bool hadSession = false;
        {
            std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
            if (!enabled_.load(std::memory_order_acquire)) { return true; }
            enabled_.store(false, std::memory_order_release);
            hadSession = activeSession_.exchange(false, std::memory_order_acq_rel);
            activeClientUuid_.clear();
            lastLaunch_ = LaunchRequest{};
            ++sessionGen_;
        }
        stopListenersUnlocked(hadSession);
        return true;
    }

    bool bound = false;
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        if (enabled_.load(std::memory_order_acquire)) { return true; }
        if (!trustStore_.initialize()) { return false; }
        bound = bindListenersLocked();
        if (bound) { enabled_.store(true, std::memory_order_release); }
    }
    if (!bound) {
        stopListenersUnlocked(false);
        return false;
    }
    return true;
}

void GameStreamHost::updateHostIdentity(HostIdentity identity) {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    options_.identity = std::move(identity);
    HostIdentity liveId = options_.identity;
    if (enabled_.load(std::memory_order_acquire)) {
        liveId.httpPort = httpServer_.boundHttpPort();
        liveId.httpsPort = httpServer_.boundHttpsPort();
        liveId.rtspPort = rtspServer_.boundPort();
        liveId.videoPort = videoSender_.boundPort();
        liveId.controlPort = controlServer_.boundPort();
        liveId.audioPort = audioSender_.boundPort();
    }
    httpRouter_.updateIdentity(liveId);
    rtspHandler_.updateIdentity(liveId);
}

bool GameStreamHost::bindListenersLocked() {
    const uint16_t reqHttp = options_.useEphemeralPortsForTest ? 0U : options_.identity.httpPort;
    const uint16_t reqHttps = options_.useEphemeralPortsForTest ? 0U : options_.identity.httpsPort;
    const uint16_t reqRtsp = options_.useEphemeralPortsForTest ? 0U : options_.identity.rtspPort;
    const uint16_t reqVideo = options_.useEphemeralPortsForTest ? 0U : options_.identity.videoPort;
    const uint16_t reqCtrl = options_.useEphemeralPortsForTest ? 0U : options_.identity.controlPort;
    const uint16_t reqAudio = options_.useEphemeralPortsForTest ? 0U : options_.identity.audioPort;

    if (!videoSender_.openUdpSocket(options_.bindHost, reqVideo)) { return false; }
    if (!audioSender_.openUdpSocket(options_.bindHost, reqAudio)) { return false; }
    if (!controlServer_.start(options_.bindHost, reqCtrl)) { return false; }
    if (!rtspServer_.start(options_.bindHost, reqRtsp)) { return false; }
    if (!httpServer_.start(options_.bindHost, reqHttp, reqHttps)) { return false; }

    HostIdentity liveId = options_.identity;
    liveId.httpPort = httpServer_.boundHttpPort();
    liveId.httpsPort = httpServer_.boundHttpsPort();
    liveId.rtspPort = rtspServer_.boundPort();
    liveId.videoPort = videoSender_.boundPort();
    liveId.controlPort = controlServer_.boundPort();
    liveId.audioPort = audioSender_.boundPort();
    httpRouter_.updateIdentity(liveId);
    rtspHandler_.updateIdentity(liveId);

    if (options_.enableMdns) {
        std::array<uint8_t, 4> ip{};
        const bool hasIp = parseIpv4Bytes(liveId.localIp, ip);
        mdnsAdvertiser_.start(liveId.hostName, liveId.hostName, liveId.httpPort, ip, hasIp);
    }
    return true;
}

void GameStreamHost::stopListenersUnlocked(bool hadSession) {
    // Stop inbound network servers first so no concurrent /launch, /resume, or
    // RTSP PLAY can restart external capture after teardown begins.
    mdnsAdvertiser_.stop();
    httpServer_.stop();
    rtspServer_.stop();
    if (mediaBridge_ != nullptr) {
        if (hadSession) {
            mediaBridge_->stopSession();
        } else {
            mediaBridge_->stopMediaCapture();
        }
    }
    controlServer_.stop();
    videoSender_.closeUdpSocket();
    audioSender_.closeUdpSocket();
    pairing_.closePairingWindows();
}

bool GameStreamHost::openPairingWindow(std::string pin, uint32_t ttlSec) {
    if (!enabled_.load(std::memory_order_acquire)) { return false; }
    return pairing_.openPinWindow(std::move(pin), ttlSec);
}

bool GameStreamHost::openOtpPairingWindow(std::string otpPin, std::string passphrase,
                                          uint32_t ttlSec) {
    if (!enabled_.load(std::memory_order_acquire)) { return false; }
    return pairing_.openOtpWindow(std::move(otpPin), std::move(passphrase), ttlSec);
}

void GameStreamHost::closePairingWindows() { pairing_.closePairingWindows(); }

std::vector<PairedClient> GameStreamHost::clients() const { return trustStore_.listClients(); }

bool GameStreamHost::setClientPermissions(std::string_view uuid, uint32_t permissions) {
    if (!trustStore_.setClientPermissions(uuid, permissions)) { return false; }
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    if (activeClientUuid_ == uuid) { controlSession_.setPermissions(permissions); }
    return true;
}

bool GameStreamHost::unpairClient(std::string_view uuid) {
    const bool removed = trustStore_.removeClient(uuid);
    onClientUnpaired(uuid);
    return removed;
}

void GameStreamHost::onClientUnpaired(std::string_view uuid) {
    pairing_.forgetClient(uuid);
    bool wasActive = false;
    uint64_t unpairedGen = 0U;
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        if (activeClientUuid_ == uuid) {
            controlSession_.queueTermination();
            activeSession_.store(false, std::memory_order_release);
            activeClientUuid_.clear();
            lastLaunch_ = LaunchRequest{};
            // Allowed edge: gamestream.host -> gamestream.rtsp (mediaConfigMutex_ not held).
            rtspHandler_.resetSession(LaunchRequest{});
            unpairedGen = ++sessionGen_;
            wasActive = true;
        }
    }
    if (wasActive && mediaBridge_ != nullptr) {
        {
            // Serialize external media teardown against onSessionLaunched() and
            // onStreamReady() via mediaConfigMutex_ -> lifecycleMutex_ (never nesting
            // service.topology under mediaConfigMutex_).
            std::lock_guard<TrackedMutex> cfgLock(mediaConfigMutex_);
            bool stillSameGen = false;
            {
                std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
                stillSameGen =
                    !activeSession_.load(std::memory_order_acquire) && sessionGen_ == unpairedGen;
            }
            if (stillSameGen) { mediaBridge_->stopSessionMedia(); }
        }
        bool stillInactive = false;
        {
            std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
            stillInactive =
                !activeSession_.load(std::memory_order_acquire) && sessionGen_ == unpairedGen;
        }
        if (stillInactive) { mediaBridge_->releaseSessionInputs(); }
    }
}

LaunchCallbackResult GameStreamHost::onSessionLaunched(const ActiveSessionLaunchEvent& ev) {
    RtspSetupTokens tokens;
    uint64_t launchGen = 0U;
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        // Allowed edges: gamestream.host -> gamestream.trustStore, gamestream.host ->
        // gamestream.rtsp.
        if (!trustStore_.findByUuid(ev.client.uuid).has_value()) {
            return LaunchCallbackResult::Unauthorized;
        }
        launchGen = ++sessionGen_;
        activeClientUuid_ = ev.client.uuid;
        activeSession_.store(true, std::memory_order_release);
        lastLaunch_ = ev.request;
        rtspHandler_.resetSession(ev.request, tokens);
    }

    bool started = true;
    bool supersededOrUnpaired = false;
    {
        std::lock_guard<TrackedMutex> cfgLock(mediaConfigMutex_);
        {
            std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
            if (!activeSession_.load(std::memory_order_acquire) || sessionGen_ != launchGen) {
                supersededOrUnpaired = true;
            }
        }
        if (!supersededOrUnpaired && mediaBridge_ != nullptr) {
            started = mediaBridge_->startSession(ev.request);
        }
        if (!supersededOrUnpaired && started) {
            std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
            if (!activeSession_.load(std::memory_order_acquire) || sessionGen_ != launchGen) {
                supersededOrUnpaired = true;
            }
        }
        if (supersededOrUnpaired && started && mediaBridge_ != nullptr) {
            bool noNewerSession = false;
            {
                std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
                noNewerSession = !activeSession_.load(std::memory_order_acquire);
            }
            if (noNewerSession) { mediaBridge_->stopSessionMedia(); }
        }
    }

    if (supersededOrUnpaired) {
        if (!trustStore_.findByUuid(ev.client.uuid).has_value()) {
            return LaunchCallbackResult::Unauthorized;
        }
        return LaunchCallbackResult::Failed;
    }
    if (!started) {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        if (sessionGen_ == launchGen) {
            activeSession_.store(false, std::memory_order_release);
            activeClientUuid_.clear();
            lastLaunch_ = LaunchRequest{};
            rtspHandler_.resetSession(LaunchRequest{});
            ++sessionGen_;
        }
        return LaunchCallbackResult::Failed;
    }

    ControlSessionConfig ctrlCfg;
    ctrlCfg.riKey = ev.request.riKey.raw();
    ctrlCfg.connectData = tokens.controlConnectData;
    ctrlCfg.initialPermissions = ev.client.permissions;
    ctrlCfg.encryptControl = true;
    controlServer_.enqueueConfigure(ctrlCfg);
    return LaunchCallbackResult::Ok;
}

void GameStreamHost::onStreamReady(const RtspSessionParams& params, const RtspSetupTokens& tokens) {
    std::lock_guard<TrackedMutex> cfgLock(mediaConfigMutex_);

    LaunchRequest launchCopy{};
    uint64_t readyGen = 0U;
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        if (!activeSession_.load(std::memory_order_acquire) || activeClientUuid_.empty()) {
            return;
        }
        readyGen = sessionGen_;
        launchCopy = lastLaunch_;
    }

    // Drain and stop any live external video/audio callbacks BEFORE mutating
    // non-atomic VideoSender / AudioSender / Opus state.
    if (mediaBridge_ != nullptr) { mediaBridge_->stopMediaCapture(); }

    VideoSenderConfig vidCfg;
    vidCfg.packetSize = params.packetSize;
    vidCfg.minBitrateKbps = params.minBitrateKbps;
    vidCfg.maxBitrateKbps = std::max(params.maxBitrateKbps, params.configuredBitrateKbps);
    vidCfg.initialBitrateKbps = params.configuredBitrateKbps;
    vidCfg.fecEnabled = params.fecEnable;
    vidCfg.minParityShards = params.minRequiredFecPackets;
    vidCfg.baseFecPercent = params.fecRepairPercent;
    vidCfg.encryptVideo = (params.encryptionEnabled & SS_ENC_VIDEO) != 0U;
    vidCfg.riKey = launchCopy.riKey.raw();
    vidCfg.riKeyId = launchCopy.riKeyId;
    vidCfg.pingPayload = tokens.videoPingPayload;
    videoSender_.configure(vidCfg);

    AudioSenderConfig audCfg;
    audCfg.channels = params.audioNumChannels;
    audCfg.encryptAudio = (params.encryptionEnabled & SS_ENC_AUDIO) != 0U;
    audCfg.riKey = launchCopy.riKey.raw();
    audCfg.riKeyId = launchCopy.riKeyId;
    audCfg.pingPayload = tokens.audioPingPayload;
    audioSender_.configure(audCfg);

    ControlSessionConfig ctrlCfg;
    ctrlCfg.riKey = launchCopy.riKey.raw();
    ctrlCfg.connectData = tokens.controlConnectData;
    ctrlCfg.initialPermissions = controlSession_.permissions();
    ctrlCfg.encryptControl = (params.encryptionEnabled & SS_ENC_CONTROL_V2) != 0U;
    controlServer_.enqueueConfigure(ctrlCfg);

    // Re-verify the exact session generation is still active BEFORE starting capture,
    // so an in-flight onStreamReady() can never resurrect a concurrently unpaired session.
    {
        std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
        if (!activeSession_.load(std::memory_order_acquire) || sessionGen_ != readyGen) { return; }
    }

    // Begin external capture/encode & 5 ms audio only after all senders are configured.
    if (mediaBridge_ != nullptr) { (void)mediaBridge_->beginStreaming(params); }
}

void GameStreamHost::onSessionCancelled() {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    controlSession_.queueTermination();
    activeSession_.store(false, std::memory_order_release);
    activeClientUuid_.clear();
    lastLaunch_ = LaunchRequest{};
    rtspHandler_.resetSession(LaunchRequest{});
    ++sessionGen_;
}

} // namespace satellite::gamestream
