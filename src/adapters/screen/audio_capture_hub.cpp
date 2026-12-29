// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/audio_capture_hub.h"

#include <algorithm>
#include <cstring>
#include <thread>
#include <utility>

namespace satellite::screen {

namespace {

constexpr float BS775_CENTER = 0.7071067811865475F;
constexpr float BS775_SURROUND = 0.7071067811865475F;

float clampUnit(float v) noexcept {
    if (v > 1.0F) return 1.0F;
    if (v < -1.0F) return -1.0F;
    return v;
}

} // namespace

void downmixVorbisToStereo(const float* inInterleaved, uint8_t inChannels, size_t frames,
                           float* outStereo) noexcept {
    if (inInterleaved == nullptr || outStereo == nullptr || frames == 0U) return;
    if (inChannels == 1U) {
        for (size_t f = 0U; f < frames; ++f) {
            const float s = clampUnit(inInterleaved[f]);
            outStereo[f * 2U] = s;
            outStereo[f * 2U + 1U] = s;
        }
        return;
    }
    if (inChannels == 2U) {
        std::memcpy(outStereo, inInterleaved, frames * 2U * sizeof(float));
        return;
    }
    if (inChannels == 6U) {
        // RFC 7845 5.1 Vorbis order: [0:FL, 1:FC, 2:FR, 3:RL, 4:RR, 5:LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const float* src = inInterleaved + f * 6U;
            const float c = src[1] * BS775_CENTER;
            outStereo[f * 2U] = clampUnit(src[0] + c + src[3] * BS775_SURROUND);
            outStereo[f * 2U + 1U] = clampUnit(src[2] + c + src[4] * BS775_SURROUND);
        }
        return;
    }
    if (inChannels == 8U) {
        // RFC 7845 7.1 Vorbis order: [0:FL, 1:FC, 2:FR, 3:SL, 4:SR, 5:RL, 6:RR, 7:LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const float* src = inInterleaved + f * 8U;
            const float c = src[1] * BS775_CENTER;
            outStereo[f * 2U] = clampUnit(src[0] + c + (src[3] + src[5]) * BS775_SURROUND);
            outStereo[f * 2U + 1U] = clampUnit(src[2] + c + (src[4] + src[6]) * BS775_SURROUND);
        }
        return;
    }
    // Generic fallback: take first two channels.
    for (size_t f = 0U; f < frames; ++f) {
        outStereo[f * 2U] = clampUnit(inInterleaved[f * inChannels]);
        outStereo[f * 2U + 1U] = clampUnit(inInterleaved[f * inChannels + 1U]);
    }
}

AudioHubSubscriber::AudioHubSubscriber(uint32_t streamId, PcSoundEncoder encoder, SoundRing& ring,
                                       PictureLink::Wake wake, uint32_t ptimeMs,
                                       uint8_t negotiatedChannels)
    : streamId_(streamId), channels_(negotiatedChannels),
      blocksPerPacket_(std::clamp<uint32_t>(ptimeMs / 5U, 1U, MAX_BLOCKS_PER_PACKET)),
      encoder_(std::move(encoder)), ring_(&ring), wake_(wake) {}

AudioHubSubscriber::AudioHubSubscriber(uint32_t streamId, ISoundSink& rawSink,
                                       uint8_t negotiatedChannels)
    : streamId_(streamId), channels_(negotiatedChannels), rawSink_(&rawSink) {}

void AudioHubSubscriber::deliver(const PcAudioBlock& block,
                                 std::chrono::steady_clock::time_point capturedAt) noexcept {
    if (block.interleaved == nullptr || block.frames == 0U || block.channels == 0U) return;

    if (rawSink_ != nullptr) {
        if (channels_ <= 2U && block.channels > 2U && block.frames == PC_SOUND_BLOCK_FRAMES) {
            downmixVorbisToStereo(block.interleaved, block.channels, block.frames,
                                  stereoScratch_.data());
            rawSink_->onSound(PcSoundBlock(stereoScratch_.data(), PC_SOUND_BLOCK_SAMPLES),
                              capturedAt);
        } else {
            rawSink_->onAudio(block, capturedAt);
        }
        return;
    }

    if (!encoder_ || ring_ == nullptr || block.frames != PC_SOUND_BLOCK_FRAMES) return;

    const size_t inSamples = static_cast<size_t>(block.frames) * block.channels;
    bool allZero = true;
    for (size_t i = 0U; i < inSamples; ++i) {
        if (block.interleaved[i] != 0.0F) {
            allZero = false;
            break;
        }
    }
    silentBlocks_ = allZero ? std::min(silentBlocks_ + 1U, TAIL_BLOCKS + 1U) : 0U;
    if (silentBlocks_ > TAIL_BLOCKS) {
        bufferedBlocks_ = 0U;
        return;
    }

    // Native multichannel match (e.g. 5.1 -> 5.1 or 7.1 -> 7.1 RFC 7845 Vorbis PCM).
    const bool directMultichannel = (channels_ > 2U && block.channels == channels_);
    const float* feedPtr = block.interleaved;
    uint8_t feedChannels = block.channels;

    if (!directMultichannel) {
        if (block.channels != 2U) {
            downmixVorbisToStereo(block.interleaved, block.channels, block.frames,
                                  stereoScratch_.data());
            feedPtr = stereoScratch_.data();
            feedChannels = 2U;
        }
    }

    if (blocksPerPacket_ == 1U) {
        SoundPacket* pkt = ring_->claim();
        if (pkt == nullptr) return;
        size_t bytes = 0U;
        if (directMultichannel) {
            bytes = encoder_->encodeMultiChannel(
                std::span<const float>(feedPtr, static_cast<size_t>(block.frames) * feedChannels),
                block.frames, pkt->bytes);
        } else {
            bytes = encoder_->encode(PcSoundBlock(feedPtr, PC_SOUND_BLOCK_SAMPLES), pkt->bytes);
        }
        if (bytes == 0U) return;
        pkt->size = static_cast<uint16_t>(bytes);
        pkt->capturedAt = capturedAt;
        ring_->publish();
        if (wake_.wake != nullptr) wake_.wake(wake_.target);
        return;
    }

    if (bufferedBlocks_ == 0U) firstCapturedAt_ = capturedAt;
    const size_t blockSamples = static_cast<size_t>(block.frames) * feedChannels;
    const size_t offset = static_cast<size_t>(bufferedBlocks_) * blockSamples;
    if (offset + blockSamples <= accumulated_.size()) {
        std::memcpy(accumulated_.data() + offset, feedPtr, blockSamples * sizeof(float));
    }
    ++bufferedBlocks_;
    if (bufferedBlocks_ < blocksPerPacket_) return;

    const size_t totalFrames = static_cast<size_t>(bufferedBlocks_) * PC_SOUND_BLOCK_FRAMES;
    bufferedBlocks_ = 0U;

    SoundPacket* pkt = ring_->claim();
    if (pkt == nullptr) return;
    size_t bytes = 0U;
    if (directMultichannel) {
        bytes = encoder_->encodeMultiChannel(
            std::span<const float>(accumulated_.data(), totalFrames * feedChannels), totalFrames,
            pkt->bytes);
    } else {
        bytes = encoder_->encodeFrames(
            std::span<const float>(accumulated_.data(), totalFrames * 2U), totalFrames, pkt->bytes);
    }
    if (bytes == 0U) return;
    pkt->size = static_cast<uint16_t>(bytes);
    pkt->capturedAt = firstCapturedAt_;
    ring_->publish();
    if (wake_.wake != nullptr) wake_.wake(wake_.target);
}

void AudioHubSubscriber::notifyFailed(int64_t code) noexcept {
    if (rawSink_ != nullptr) rawSink_->onSoundFailed(code);
}

bool AudioCaptureHub::addSubscriber(std::unique_ptr<AudioHubSubscriber> sub) {
    if (!sub || sub->streamId() == 0U) return false;
    const uint32_t sid = sub->streamId();
    removeSubscriber(sid);

    for (Slot& slot : slots_) {
        if (slot.ptr.load(std::memory_order_seq_cst) == nullptr) {
            slot.owned = std::move(sub);
            slot.streamId.store(sid, std::memory_order_relaxed);
            slot.ptr.store(slot.owned.get(), std::memory_order_seq_cst);
            activeCount_.fetch_add(1U, std::memory_order_acq_rel);
            return true;
        }
    }
    return false;
}

void AudioCaptureHub::removeSubscriber(uint32_t streamId) noexcept {
    std::unique_ptr<AudioHubSubscriber> retired;
    for (Slot& slot : slots_) {
        if (slot.streamId.load(std::memory_order_acquire) == streamId &&
            slot.ptr.load(std::memory_order_seq_cst) != nullptr) {
            // Dekker sync with audioPass_.enter() (both seq_cst) guarantees AudioWorker
            // either observes nullptr before entering or finishes before waitForAudioPass returns.
            slot.ptr.store(nullptr, std::memory_order_seq_cst);
            slot.streamId.store(0U, std::memory_order_release);
            activeCount_.fetch_sub(1U, std::memory_order_acq_rel);
            retired = std::move(slot.owned);
            break;
        }
    }
    if (retired) {
        waitForAudioPass();
        // `retired` destroyed safely after AudioWorker leaves current pass.
    }
}

void AudioCaptureHub::clearSubscribers() noexcept {
    std::vector<std::unique_ptr<AudioHubSubscriber>> retired;
    for (Slot& slot : slots_) {
        if (slot.ptr.load(std::memory_order_seq_cst) != nullptr) {
            slot.ptr.store(nullptr, std::memory_order_seq_cst);
            slot.streamId.store(0U, std::memory_order_release);
            retired.push_back(std::move(slot.owned));
        }
    }
    activeCount_.store(0U, std::memory_order_release);
    if (!retired.empty()) waitForAudioPass();
}

void AudioCaptureHub::waitForAudioPass() const noexcept {
    const uint64_t seen = audioPass_.now();
    if ((seen & 1U) == 0U) return;
    while (!audioPass_.isPast(seen)) { std::this_thread::yield(); }
}

std::optional<int64_t> AudioCaptureHub::lastFailure() const noexcept {
    if (!failed_.load(std::memory_order_acquire)) return std::nullopt;
    return failedCode_.load(std::memory_order_relaxed);
}

void AudioCaptureHub::clearFailure() noexcept {
    failed_.store(false, std::memory_order_release);
    failedCode_.store(0, std::memory_order_relaxed);
}

void AudioCaptureHub::onSound(PcSoundBlock block,
                              std::chrono::steady_clock::time_point capturedAt) noexcept {
    PcAudioBlock audio;
    audio.interleaved = block.data();
    audio.frames = static_cast<uint16_t>(PC_SOUND_BLOCK_FRAMES);
    audio.channels = static_cast<uint8_t>(PC_SOUND_CHANNELS);
    onAudio(audio, capturedAt);
}

void AudioCaptureHub::onAudio(const PcAudioBlock& block,
                              std::chrono::steady_clock::time_point capturedAt) noexcept {
    audioPass_.enter();
    for (Slot& slot : slots_) {
        if (AudioHubSubscriber* const sub = slot.ptr.load(std::memory_order_seq_cst)) {
            sub->deliver(block, capturedAt);
        }
    }
    audioPass_.leave();
}

void AudioCaptureHub::onSoundFailed(int64_t code) noexcept {
    failedCode_.store(code, std::memory_order_relaxed);
    failed_.store(true, std::memory_order_release);
    audioPass_.enter();
    for (Slot& slot : slots_) {
        if (AudioHubSubscriber* const sub = slot.ptr.load(std::memory_order_seq_cst)) {
            sub->notifyFailed(code);
        }
    }
    audioPass_.leave();
}

} // namespace satellite::screen
