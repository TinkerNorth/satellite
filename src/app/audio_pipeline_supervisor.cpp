// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/audio_pipeline_supervisor.h"

#include "adapters/screen/pc_sound_encoder.h"
#include "app/screen_service.h"

#include <algorithm>
#include <mutex>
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

void AudioPipelineSupervisor::detach(ScreenService& svc) {
    if (!audioPortStarted_ && soundStream_ == 0U && audioSubscribers_.empty()) { return; }
    const bool hadExternal = audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) ||
                             (soundStream_ == GAMESTREAM_ATTACHMENT_ID);
    if (audioPortStarted_) {
        svc.onPort([&svc] { svc.ports_.sound.stop(); });
        audioPortStarted_ = false;
    }
    svc.audioHub_.clearSubscribers();
    svc.audioHub_.clearFailure();
    audioSubscribers_.clear();
    soundStream_ = 0U;
    soundChannels_ = 0U;
    capturedChannels_ = 2U;
    soundPtimeMs_ = 5U;
    soundStrategyStarted_ = SoundStrategy::Auto;
    soundSourceStarted_ = AudioSourceKind::SystemDefault;
    targetPidStarted_ = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.domain_.capabilitiesMut().capturedAudioChannels = 2U;
        svc.domain_.capabilitiesMut().audioRecovering = false;
        svc.domain_.capabilitiesMut().soundStrategyLocked = false;
        if (hadExternal) {
            svc.externalSoundActive_ = false;
            svc.externalSoundGen_ = 0U;
        }
    }
    if (hadExternal) { svc.externalStopCv_.notify_all(); }
}

void AudioPipelineSupervisor::removeSubscriber(ScreenService& svc, uint32_t streamId) {
    const auto it = audioSubscribers_.find(streamId);
    if (it == audioSubscribers_.end()) { return; }
    const bool wasExternal = it->second.isExternal;
    svc.audioHub_.removeSubscriber(streamId);
    audioSubscribers_.erase(it);
    if (wasExternal) {
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            svc.externalSoundActive_ = false;
            svc.externalSoundGen_ = 0U;
        }
        svc.externalStopCv_.notify_all();
    }
    if (audioSubscribers_.empty()) {
        detach(svc);
    } else {
        soundStream_ = audioSubscribers_.begin()->first;
    }
}

void AudioPipelineSupervisor::converge(ScreenService& svc) {
    struct WantedAudioSub {
        uint8_t channels = 2U;
        uint32_t ptimeMs = 5U;
        bool inbandFec = false;
        bool isExternal = false;
        uint64_t externalGen = 0U;
        AudioRouteMode route = AudioRouteMode::WithStream;
        AudioSourceKind source = AudioSourceKind::SystemDefault;
        uint32_t targetPid = 0U;
        SoundRing* ring = nullptr;
    };

    std::map<uint32_t, WantedAudioSub> wantedSubs;
    std::optional<SoundStrategy> wantedSoundPref;
    bool anyRouteBoth = false;
    AudioSourceKind wantedSource = AudioSourceKind::SystemDefault;
    uint32_t wantedTargetPid = 0U;
    const bool soundHealthy =
        svc.soundReason_.load(std::memory_order_seq_cst) == SoundReason::None &&
        svc.soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;

    const auto& activeCast = svc.castSupervisor_.get().activeCast();
    if (soundHealthy && !svc.stopping_.load(std::memory_order_seq_cst)) {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        if (activeCast && activeCast->srtpReady && activeCast->hasAudio &&
            activeCast->soundWanted) {
            if (CastLane* cast = svc.lanes_.cast()) {
                AudioRouteMode castRoute = AudioRouteMode::WithStream;
                if (const StreamEntry* cs = svc.domain_.findCastStream(activeCast->device)) {
                    castRoute = cs->audioRoute;
                }
                if (castRoute == AudioRouteMode::Both) { anyRouteBoth = true; }
                wantedSubs.emplace(CAST_ATTACHMENT_ID,
                                   WantedAudioSub{2U, activeCast->audioPtimeMs,
                                                  activeCast->audioInbandFec, false, 0U, castRoute,
                                                  AudioSourceKind::SystemDefault, 0U,
                                                  &cast->sound});
            }
        }
        for (const auto& [id, stream] : svc.streams_) {
            ScreenLane* lane = svc.lanes_.find(id);
            if (stream.params.audioChannels == 0U || lane == nullptr) { continue; }
            AudioRouteMode route = AudioRouteMode::WithStream;
            AudioSourceKind source = AudioSourceKind::SystemDefault;
            uint32_t targetPid = 0U;
            std::optional<SoundStrategy> entryStrategy;
            if (const StreamEntry* entry = svc.domain_.findStream(id)) {
                route = entry->audioRoute;
                source = entry->audioSource;
                targetPid = entry->audioTargetPid;
                if (entry->soundStrategy != SoundStrategy::Auto) {
                    entryStrategy = entry->soundStrategy;
                }
                if (route == AudioRouteMode::Off || route == AudioRouteMode::PcOnly) { continue; }
            }
            if (route == AudioRouteMode::Both) { anyRouteBoth = true; }
            if ((source == AudioSourceKind::ProcessTree ||
                 source == AudioSourceKind::SystemExclude) &&
                targetPid != 0U && wantedTargetPid == 0U) {
                wantedSource = source;
                wantedTargetPid = targetPid;
            }
            wantedSubs.emplace(id, WantedAudioSub{stream.params.audioChannels, 5U, false, false, 0U,
                                                  route, source, targetPid, &lane->sound});
            if (!wantedSoundPref) {
                if (stream.quickSettings.soundStrategy) {
                    wantedSoundPref = stream.quickSettings.soundStrategy;
                } else if (entryStrategy) {
                    wantedSoundPref = entryStrategy;
                }
            }
        }
        if (svc.externalMedia_ && svc.externalMedia_->req.audioChannels > 0U &&
            svc.externalMedia_->sink != nullptr) {
            wantedSubs.emplace(GAMESTREAM_ATTACHMENT_ID,
                               WantedAudioSub{svc.externalMedia_->req.audioChannels, 5U, false,
                                              true, svc.externalGen_, AudioRouteMode::WithStream,
                                              AudioSourceKind::SystemDefault, 0U, nullptr});
        }
    }

    if (wantedSubs.empty()) {
        detach(svc);
        return;
    }

    // AUD-2: AudioRouteMode::Both requires host speakers audible -> force LoopbackShared.
    SoundStrategy wantedSoundStrategy = svc.configuredSoundStrategy();
    if (anyRouteBoth) {
        wantedSoundStrategy = SoundStrategy::LoopbackShared;
    } else if (wantedSoundPref) {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        wantedSoundStrategy = svc.effectiveSoundStrategyForLocked(wantedSoundPref);
    }

    uint8_t maxChannels = 2U;
    for (const auto& [sid, sub] : wantedSubs) {
        (void)sid;
        maxChannels = std::max(maxChannels, sub.channels);
    }

    // Remove departed or reconfigured subscribers from AudioCaptureHub without stopping capture.
    bool externalRemoved = false;
    for (auto it = audioSubscribers_.begin(); it != audioSubscribers_.end();) {
        const auto wit = wantedSubs.find(it->first);
        const bool same = wit != wantedSubs.end() && wit->second.channels == it->second.channels &&
                          wit->second.ptimeMs == it->second.ptimeMs &&
                          wit->second.inbandFec == it->second.inbandFec &&
                          wit->second.isExternal == it->second.isExternal &&
                          wit->second.externalGen == it->second.externalGen;
        if (!same) {
            if (it->first == GAMESTREAM_ATTACHMENT_ID) { externalRemoved = true; }
            svc.audioHub_.removeSubscriber(it->first);
            it = audioSubscribers_.erase(it);
        } else {
            ++it;
        }
    }
    if (externalRemoved && !wantedSubs.contains(GAMESTREAM_ATTACHMENT_ID)) {
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            svc.externalSoundActive_ = false;
            svc.externalSoundGen_ = 0U;
        }
        svc.externalStopCv_.notify_all();
    }

    // Add newly active subscribers to AudioCaptureHub (supporting simultaneous Native + Cast +
    // GameStream with per-subscriber 2.0/5.1/7.1 Opus encoding & RFC 7845 mix matrix).
    for (const auto& [sid, sub] : wantedSubs) {
        if (audioSubscribers_.contains(sid)) { continue; }
        if (sub.isExternal) {
            bool staleExternal = false;
            {
                const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                if (!svc.externalMedia_ || svc.externalGen_ != sub.externalGen ||
                    svc.externalMedia_->sink == nullptr) {
                    staleExternal = true;
                } else {
                    svc.externalSoundSink_.reset(svc.externalMedia_->sink, sub.channels);
                    svc.externalSoundActive_ = true;
                    svc.externalSoundGen_ = sub.externalGen;
                }
            }
            if (staleExternal) { continue; }
            if (svc.audioHub_.addSubscriber(std::make_unique<AudioHubSubscriber>(
                    sid, svc.externalSoundSink_, sub.channels))) {
                audioSubscribers_.emplace(
                    sid, ActiveAudioSub{sub.channels, sub.ptimeMs, false, true, sub.externalGen});
            }
            continue;
        }
        if (sub.ring == nullptr) { continue; }
        std::optional<PcSoundEncoder> encoder =
            PcSoundEncoder::create(sub.channels, sub.ptimeMs, sub.inbandFec);
        if (!encoder) {
            svc.failSound(SoundReason::CaptureFailed, 0, "the encoder could not be made");
            return;
        }
        if (svc.audioHub_.addSubscriber(std::make_unique<AudioHubSubscriber>(
                sid, std::move(*encoder), *sub.ring, svc.lanes_.senderWake(), sub.ptimeMs,
                sub.channels))) {
            audioSubscribers_.emplace(
                sid, ActiveAudioSub{sub.channels, sub.ptimeMs, sub.inbandFec, false, 0U});
        }
    }

    if (audioSubscribers_.empty()) {
        detach(svc);
        return;
    }

    soundStream_ = audioSubscribers_.begin()->first;
    // M-2: soundStrategyLocked reflects BOTH owner-pinned strategy and active AudioRouteMode::Both,
    // updated even on the no-restart fast path so stale locked state never lingers.
    const bool strategyLocked =
        (svc.configuredSoundStrategy() != SoundStrategy::Auto) || anyRouteBoth;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.domain_.capabilitiesMut().soundStrategyLocked = strategyLocked;
    }
    // AUD-1 / AUD-5: never restart ISoundPort on downgrade (7.1 -> 5.1 -> 2.0) when capture
    // is already running at >= maxChannels with the same strategy/source/pid!
    const bool needPortRestart =
        !audioPortStarted_ || wantedSoundStrategy != soundStrategyStarted_ ||
        wantedSource != soundSourceStarted_ || wantedTargetPid != targetPidStarted_ ||
        maxChannels > capturedChannels_;
    if (!needPortRestart) {
        soundChannels_ = maxChannels;
        return;
    }

    if (audioPortStarted_) {
        svc.onPort([&svc] { svc.ports_.sound.stop(); });
        audioPortStarted_ = false;
    }
    svc.audioHub_.clearFailure();
    soundChannels_ = maxChannels;
    soundPtimeMs_ = wantedSubs.begin()->second.ptimeMs;
    soundStrategyStarted_ = wantedSoundStrategy;
    soundSourceStarted_ = wantedSource;
    targetPidStarted_ = wantedTargetPid;

    SoundStart soundWhat;
    soundWhat.strategy = wantedSoundStrategy;
    soundWhat.requestedChannels = maxChannels;
    soundWhat.sourceKind = wantedSource;
    soundWhat.targetPid = wantedTargetPid;
    const SoundStartResult started =
        svc.onPort([&] { return svc.ports_.sound.start(soundWhat, svc.audioHub_); });
    if (!started.started) {
        detach(svc);
        svc.failSound(started.reason, started.code, started.detail);
        return;
    }
    audioPortStarted_ = true;
    capturedChannels_ = started.capturedChannels > 0U ? started.capturedChannels : maxChannels;
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.domain_.capabilitiesMut().capturedAudioChannels = capturedChannels_;
        svc.domain_.capabilitiesMut().audioRecovering = false;
        svc.domain_.capabilitiesMut().soundStrategyLocked = strategyLocked;
    }
}

void AudioPipelineSupervisor::watch(ScreenService& svc) {
    if (audioSubscribers_.contains(GAMESTREAM_ATTACHMENT_ID) && svc.externalSoundSink_.failed()) {
        svc.audioHub_.removeSubscriber(GAMESTREAM_ATTACHMENT_ID);
        audioSubscribers_.erase(GAMESTREAM_ATTACHMENT_ID);
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            svc.externalSoundActive_ = false;
            svc.externalSoundGen_ = 0U;
        }
        svc.externalStopCv_.notify_all();
        if (audioSubscribers_.empty()) {
            detach(svc);
            svc.takeSoundAway(SoundReason::CaptureFailed, "the capture stopped by itself");
        }
        return;
    }
    if (!audioPortStarted_) { return; }
    const std::optional<int64_t> failure = svc.audioHub_.lastFailure();
    if (!failure) { return; }
    {
        const std::lock_guard<TrackedMutex> lock(svc.mutex_);
        svc.domain_.capabilitiesMut().audioRecovering = true;
    }
    svc.failSound(SoundReason::CaptureFailed, *failure, "the capture stopped by itself");
}

} // namespace satellite::screen
