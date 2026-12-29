// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/audio_pipeline_supervisor.h"

#include "adapters/screen/pc_sound_encoder.h"
#include "app/supervisor_host.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

// ---- ExternalSoundSink (hot-path lock-free, AUD-8 discrete 5.1/7.1) ----

void ExternalSoundSink::reset(IExternalMediaSink* sink, uint8_t channels) noexcept {
    channels_.store((channels == 6U || channels == 8U) ? channels : uint8_t{2U},
                    std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    sink_.store(sink, std::memory_order_seq_cst);
}

void ExternalSoundSink::detachSink() noexcept {
    sink_.store(nullptr, std::memory_order_seq_cst);
    while (inFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
}

void ExternalSoundSink::onSound(PcSoundBlock block,
                                std::chrono::steady_clock::time_point) noexcept {
    inFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (IExternalMediaSink* const s = sink_.load(std::memory_order_seq_cst); s != nullptr) {
        const uint8_t dstCh = channels_.load(std::memory_order_acquire);
        if (dstCh == 2U) {
            s->onExternalAudioPcm5ms(block.data(), block.size());
        } else {
            const size_t total = PC_SOUND_BLOCK_FRAMES * size_t{dstCh};
            convertVorbisChannels(block.data(), 2U, dstCh, PC_SOUND_BLOCK_FRAMES, mixBuf_.data());
            s->onExternalAudioPcm5ms(mixBuf_.data(), total);
        }
    }
    inFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void ExternalSoundSink::onAudio(const PcAudioBlock& block,
                                std::chrono::steady_clock::time_point) noexcept {
    inFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (IExternalMediaSink* const s = sink_.load(std::memory_order_seq_cst);
        s != nullptr && block.interleaved != nullptr && block.frames > 0U && block.channels > 0U) {
        const uint8_t dstCh = channels_.load(std::memory_order_acquire);
        if (block.channels == dstCh) {
            s->onExternalAudioPcm5ms(block.interleaved, block.frames * size_t{dstCh});
        } else if (block.frames <= PC_SOUND_BLOCK_FRAMES) {
            convertVorbisChannels(block.interleaved, block.channels, dstCh, block.frames,
                                  mixBuf_.data());
            s->onExternalAudioPcm5ms(mixBuf_.data(), block.frames * size_t{dstCh});
        }
    }
    inFlight_.fetch_sub(1U, std::memory_order_seq_cst);
}

void ExternalSoundSink::onSoundFailed(int64_t) noexcept {
    failed_.store(true, std::memory_order_release);
}

// ---- AudioPipelineSupervisor (ThreadRole::ScreenWorker) ----

void AudioPipelineSupervisor::detach(IAudioSupervisorHost& host) {
    if (!audioPortStarted_ && soundStream_ == 0U && audioSubscribers_.empty()) { return; }
    const bool hadExternal = audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) ||
                             (soundStream_ == GAMESTREAM_ATTACHMENT_ID);
    if (audioPortStarted_) {
        invokeOnPort(host, [&host] { host.soundPort().stop(); });
        audioPortStarted_ = false;
    }
    host.audioHub().clearSubscribers();
    host.audioHub().clearFailure();
    audioSubscribers_.clear();
    soundStream_ = 0U;
    soundChannels_ = 0U;
    capturedChannels_ = 2U;
    soundPtimeMs_ = 5U;
    soundStrategyStarted_ = SoundStrategy::Auto;
    soundSourceStarted_ = AudioSourceKind::SystemDefault;
    targetPidStarted_ = 0U;
    host.updateAudioRuntimeState(/*capturedChannels=*/2U, /*audioRecovering=*/false,
                                 /*soundStrategyLocked=*/false);
    if (hadExternal) { host.onExternalAudioDetached(); }
}

void AudioPipelineSupervisor::removeSubscriber(IAudioSupervisorHost& host, uint32_t streamId) {
    const auto it = audioSubscribers_.find(streamId);
    if (it == audioSubscribers_.end()) { return; }
    const bool wasExternal = it->second.isExternal;
    host.audioHub().removeSubscriber(streamId);
    audioSubscribers_.erase(it);
    if (wasExternal) { host.onExternalAudioDetached(); }
    if (audioSubscribers_.empty()) {
        detach(host);
    } else {
        soundStream_ = audioSubscribers_.begin()->first;
    }
}

void AudioPipelineSupervisor::converge(IAudioSupervisorHost& host) {
    const AudioConvergenceSnapshot snap = host.snapshotAudioConvergence();
    if (!snap.soundHealthy || snap.stopping || snap.wanted.empty()) {
        detach(host);
        return;
    }

    // AUD-2: AudioRouteMode::Both requires host speakers audible -> force LoopbackShared.
    const SoundStrategy wantedSoundStrategy =
        snap.anyRouteBoth ? SoundStrategy::LoopbackShared : snap.effectiveStrategy;

    uint8_t maxChannels = 2U;
    for (const auto& [sid, sub] : snap.wanted) {
        (void)sid;
        maxChannels = std::max(maxChannels, sub.channels);
    }

    // Remove departed or reconfigured subscribers from AudioCaptureHub without stopping capture.
    bool externalRemoved = false;
    for (auto it = audioSubscribers_.begin(); it != audioSubscribers_.end();) {
        const auto wit = snap.wanted.find(it->first);
        const bool same = wit != snap.wanted.end() && wit->second.channels == it->second.channels &&
                          wit->second.ptimeMs == it->second.ptimeMs &&
                          wit->second.inbandFec == it->second.inbandFec &&
                          wit->second.isExternal == it->second.isExternal &&
                          wit->second.externalGen == it->second.externalGen;
        if (!same) {
            if (it->first == GAMESTREAM_ATTACHMENT_ID) { externalRemoved = true; }
            host.audioHub().removeSubscriber(it->first);
            it = audioSubscribers_.erase(it);
        } else {
            ++it;
        }
    }
    if (externalRemoved && !snap.wanted.contains(GAMESTREAM_ATTACHMENT_ID)) {
        host.onExternalAudioDetached();
    }

    // Add newly active subscribers to AudioCaptureHub (supporting simultaneous Native + Cast +
    // GameStream with per-subscriber 2.0/5.1/7.1 Opus encoding & RFC 7845 mix matrix).
    for (const auto& [sid, sub] : snap.wanted) {
        if (audioSubscribers_.contains(sid)) { continue; }
        if (sub.isExternal) {
            if (!host.tryActivateExternalAudio(sub.externalGen, sub.channels)) { continue; }
            if (host.audioHub().addSubscriber(std::make_unique<AudioHubSubscriber>(
                    sid, host.externalSoundSink(), sub.channels))) {
                audioSubscribers_.emplace(
                    sid, ActiveAudioSub{sub.channels, sub.ptimeMs, false, true, sub.externalGen});
            }
            continue;
        }
        if (sub.ring == nullptr) { continue; }
        std::optional<PcSoundEncoder> encoder =
            PcSoundEncoder::create(sub.channels, sub.ptimeMs, sub.inbandFec);
        if (!encoder) {
            host.onSoundFailed(SoundReason::CaptureFailed, 0, "the encoder could not be made");
            return;
        }
        if (host.audioHub().addSubscriber(std::make_unique<AudioHubSubscriber>(
                sid, std::move(*encoder), *sub.ring, host.senderWake(), sub.ptimeMs,
                sub.channels))) {
            audioSubscribers_.emplace(
                sid, ActiveAudioSub{sub.channels, sub.ptimeMs, sub.inbandFec, false, 0U});
        }
    }

    if (audioSubscribers_.empty()) {
        detach(host);
        return;
    }

    soundStream_ = audioSubscribers_.begin()->first;
    // M-2: soundStrategyLocked reflects BOTH owner-pinned strategy and active AudioRouteMode::Both,
    // updated even on the no-restart fast path so stale locked state never lingers.
    const bool strategyLocked =
        (snap.configuredStrategy != SoundStrategy::Auto) || snap.anyRouteBoth;
    // AUD-1 / AUD-5: never restart ISoundPort on downgrade (7.1 -> 5.1 -> 2.0) when capture
    // is already running at >= maxChannels with the same strategy/source/pid!
    const bool needPortRestart =
        !audioPortStarted_ || wantedSoundStrategy != soundStrategyStarted_ ||
        snap.wantedSource != soundSourceStarted_ || snap.wantedTargetPid != targetPidStarted_ ||
        maxChannels > capturedChannels_;
    if (!needPortRestart) {
        soundChannels_ = maxChannels;
        host.updateAudioRuntimeState(capturedChannels_, /*audioRecovering=*/false, strategyLocked);
        return;
    }

    if (audioPortStarted_) {
        invokeOnPort(host, [&host] { host.soundPort().stop(); });
        audioPortStarted_ = false;
    }
    host.audioHub().clearFailure();
    soundChannels_ = maxChannels;
    soundPtimeMs_ = snap.wanted.begin()->second.ptimeMs;
    soundStrategyStarted_ = wantedSoundStrategy;
    soundSourceStarted_ = snap.wantedSource;
    targetPidStarted_ = snap.wantedTargetPid;

    SoundStart soundWhat;
    soundWhat.strategy = wantedSoundStrategy;
    soundWhat.requestedChannels = maxChannels;
    soundWhat.sourceKind = snap.wantedSource;
    soundWhat.targetPid = snap.wantedTargetPid;
    const SoundStartResult started =
        invokeOnPort(host, [&] { return host.soundPort().start(soundWhat, host.audioHub()); });
    if (!started.started) {
        detach(host);
        host.onSoundFailed(started.reason, started.code, started.detail);
        return;
    }
    audioPortStarted_ = true;
    capturedChannels_ = started.capturedChannels > 0U ? started.capturedChannels : maxChannels;
    host.updateAudioRuntimeState(capturedChannels_, /*audioRecovering=*/false, strategyLocked);
}

void AudioPipelineSupervisor::watch(IAudioSupervisorHost& host) {
    if (audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) && host.externalSoundSink().failed()) {
        host.audioHub().removeSubscriber(GAMESTREAM_ATTACHMENT_ID);
        audioSubscribers_.erase(GAMESTREAM_ATTACHMENT_ID);
        host.onExternalAudioDetached();
        if (audioSubscribers_.empty()) {
            detach(host);
            host.onSoundTemporarilyUnavailable(SoundReason::CaptureFailed,
                                               "the capture stopped by itself");
        }
        return;
    }
    if (!audioPortStarted_) { return; }
    const std::optional<int64_t> failure = host.audioHub().lastFailure();
    if (!failure) { return; }
    host.updateAudioRuntimeState(capturedChannels_, /*audioRecovering=*/true,
                                 soundStrategyStarted_ != SoundStrategy::Auto);
    host.onSoundFailed(SoundReason::CaptureFailed, *failure, "the capture stopped by itself");
}

} // namespace satellite::screen
