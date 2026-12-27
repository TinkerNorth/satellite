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
        [this](const ActiveSessionLaunchEvent& ev) { onSessionLaunched(ev); });
    httpRouter_.setCancelCallback([this] { onSessionCancelled(); });
    rtspHandler_.setStreamReadyCallback(
        [this](const RtspSessionParams& params, const RtspSetupTokens& tokens) {
            onStreamReady(params, tokens);
        });
}

GameStreamHost::~GameStreamHost() { stop(); }

bool GameStreamHost::start() {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    if (!initialized_) {
        if (!trustStore_.initialize()) { return false; }
        initialized_ = true;
    }
    if (enabled_.load(std::memory_order_acquire)) { return bindListenersLocked(); }
    return true;
}

void GameStreamHost::stop() {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    stopListenersLocked();
    enabled_.store(false, std::memory_order_release);
}

bool GameStreamHost::setEnabled(bool enabled) {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    if (enabled == enabled_.load(std::memory_order_acquire)) { return true; }
    if (!enabled) {
        stopListenersLocked();
        enabled_.store(false, std::memory_order_release);
        return true;
    }
    if (!initialized_) {
        if (!trustStore_.initialize()) { return false; }
        initialized_ = true;
    }
    if (!bindListenersLocked()) {
        stopListenersLocked();
        return false;
    }
    enabled_.store(true, std::memory_order_release);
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

void GameStreamHost::stopListenersLocked() {
    const bool hadSession = activeSession_.exchange(false, std::memory_order_acq_rel);
    if (hadSession && mediaBridge_ != nullptr) { mediaBridge_->stopSession(); }
    mdnsAdvertiser_.stop();
    httpServer_.stop();
    rtspServer_.stop();
    controlServer_.stop();
    videoSender_.closeUdpSocket();
    audioSender_.closeUdpSocket();
    pairing_.closePairingWindows();
    activeClientUuid_.clear();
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
    if (!removed) { return false; }
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    if (activeClientUuid_ == uuid) {
        controlSession_.queueTermination();
        activeClientUuid_.clear();
    }
    return true;
}

void GameStreamHost::onSessionLaunched(const ActiveSessionLaunchEvent& ev) {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    activeClientUuid_ = ev.client.uuid;
    activeSession_.store(true, std::memory_order_release);
    lastLaunch_ = ev.request;

    RtspSetupTokens tokens;
    rtspHandler_.resetSession(ev.request, tokens);

    ControlSessionConfig ctrlCfg;
    ctrlCfg.riKey = ev.request.riKey;
    ctrlCfg.connectData = tokens.controlConnectData;
    ctrlCfg.initialPermissions = ev.client.permissions;
    ctrlCfg.encryptControl = true;
    controlSession_.configure(ctrlCfg);
}

void GameStreamHost::onStreamReady(const RtspSessionParams& params, const RtspSetupTokens& tokens) {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);

    VideoSenderConfig vidCfg;
    vidCfg.packetSize = params.packetSize;
    vidCfg.minBitrateKbps = params.minBitrateKbps;
    vidCfg.maxBitrateKbps = std::max(params.maxBitrateKbps, params.configuredBitrateKbps);
    vidCfg.initialBitrateKbps = params.configuredBitrateKbps;
    vidCfg.fecEnabled = params.fecEnable;
    vidCfg.minParityShards = params.minRequiredFecPackets;
    vidCfg.baseFecPercent = params.fecRepairPercent;
    vidCfg.encryptVideo = (params.encryptionEnabled & SS_ENC_VIDEO) != 0U;
    vidCfg.riKey = lastLaunch_.riKey;
    vidCfg.riKeyId = lastLaunch_.riKeyId;
    vidCfg.pingPayload = tokens.videoPingPayload;
    videoSender_.configure(vidCfg);

    AudioSenderConfig audCfg;
    audCfg.channels = params.audioNumChannels;
    audCfg.encryptAudio = (params.encryptionEnabled & SS_ENC_AUDIO) != 0U;
    audCfg.riKey = lastLaunch_.riKey;
    audCfg.riKeyId = lastLaunch_.riKeyId;
    audCfg.pingPayload = tokens.audioPingPayload;
    audioSender_.configure(audCfg);

    ControlSessionConfig ctrlCfg;
    ctrlCfg.riKey = lastLaunch_.riKey;
    ctrlCfg.connectData = tokens.controlConnectData;
    ctrlCfg.initialPermissions = controlSession_.permissions();
    ctrlCfg.encryptControl = (params.encryptionEnabled & SS_ENC_CONTROL_V2) != 0U;
    controlSession_.configure(ctrlCfg);
}

void GameStreamHost::onSessionCancelled() {
    std::lock_guard<TrackedMutex> lock(lifecycleMutex_);
    controlSession_.queueTermination();
    activeSession_.store(false, std::memory_order_release);
    activeClientUuid_.clear();
}

} // namespace satellite::gamestream
