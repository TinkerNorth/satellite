// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/session/outbound_audio_router.h"

#include "core/audio/haptic_envelope.h"

#include <cstring>
#include <thread>

namespace satellite::session {

void OutboundAudioRouter::stageCodecsForSerial(uint32_t serial, bool mic, bool speaker,
                                               bool haptic) {
    if (audioCodecs_ == nullptr || serial == 0U ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    if (mic) { mic_.stageDecoder(serial, audioCodecs_->makeMicDecoder()); }
    if (speaker) {
        auto enc = audioCodecs_->makeSpeakerEncoder();
        delete stagedSpeakerEnc_[serial].exchange(enc.release(), std::memory_order_acq_rel);
    }
    if (haptic) {
        auto enc = audioCodecs_->makeHapticEncoder();
        delete stagedHapticEnc_[serial].exchange(enc.release(), std::memory_order_acq_rel);
    }
}

void OutboundAudioRouter::clearStagedCodecsForSerial(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    mic_.clearStagedDecoder(serial);
    delete stagedSpeakerEnc_[serial].exchange(nullptr, std::memory_order_acq_rel);
    delete stagedHapticEnc_[serial].exchange(nullptr, std::memory_order_acq_rel);
}

void OutboundAudioRouter::clearAllStagedCodecs() noexcept {
    for (uint32_t serial = 1; serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS); ++serial) {
        clearStagedCodecsForSerial(serial);
    }
}

OutboundAudioRouter::AudioLane& OutboundAudioRouter::audioLane(OutboundAudioLane lane,
                                                               uint32_t serial, uint32_t gen) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    AudioLane& state = speaker ? speakerLanes_[serial] : hapticLanes_[serial];
    if (state.gen == gen) return state;
    state.gen = gen;
    auto& staged = speaker ? stagedSpeakerEnc_[serial] : stagedHapticEnc_[serial];
    state.encoder.reset(staged.exchange(nullptr, std::memory_order_acq_rel));
    state.pendingCount = 0;
    state.seq = 0;
    return state;
}

bool OutboundAudioRouter::handleSpeakerAudio(uint32_t serial, const int16_t* stereo48k,
                                             size_t frames, bool policyAllowed) {
    if (stereo48k == nullptr || frames == 0U) return false;
    if (!policyAllowed) return false;

    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return false;
    if ((target.caps & CAP_SPEAKER) == 0) return false;
    return encodeAndSend(OutboundAudioLane::Speaker, serial, target, stereo48k, frames);
}

bool OutboundAudioRouter::handleHapticAudio(uint32_t serial, const int16_t* stereo48k,
                                            size_t frames, bool policyAllowed) {
    if (stereo48k == nullptr || frames == 0U) return false;
    if (!policyAllowed) return false;

    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return false;

    if ((target.caps & CAP_HAPTIC_AUDIO) != 0) {
        return encodeAndSend(OutboundAudioLane::Haptic, serial, target, stereo48k, frames);
    }
    if ((target.caps & CAP_RUMBLE) == 0) return false;

    AudioLane& lane = audioLane(OutboundAudioLane::Haptic, serial, target.gen);
    const size_t frameSamples = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS;
    size_t consumed = 0;
    if (lane.pendingCount > 0) {
        const size_t need = frameSamples - lane.pendingCount;
        const size_t offered = frames * AUDIO_HAPTIC_CHANNELS;
        const size_t take = need < offered ? need : offered;
        std::memcpy(lane.pending.data() + lane.pendingCount, stereo48k, take * sizeof(int16_t));
        lane.pendingCount += take;
        consumed = take / AUDIO_HAPTIC_CHANNELS;
        if (lane.pendingCount < frameSamples) return true;
        reduceHapticWindow(serial, target.gen, lane.pending.data());
        lane.pendingCount = 0;
    }
    while (frames - consumed >= static_cast<size_t>(AUDIO_FRAME_SAMPLES)) {
        reduceHapticWindow(serial, target.gen, stereo48k + consumed * AUDIO_HAPTIC_CHANNELS);
        consumed += AUDIO_FRAME_SAMPLES;
    }
    if (consumed < frames) {
        const size_t tailSamples = (frames - consumed) * AUDIO_HAPTIC_CHANNELS;
        std::memcpy(lane.pending.data(), stereo48k + consumed * AUDIO_HAPTIC_CHANNELS,
                    tailSamples * sizeof(int16_t));
        lane.pendingCount = tailSamples;
    }
    return true;
}

void OutboundAudioRouter::reduceHapticWindow(uint32_t serial, uint32_t gen, const int16_t* frame) {
    const RumbleReport level =
        satellite::audio::hapticWindowToRumble(frame, static_cast<size_t>(AUDIO_FRAME_SAMPLES));
    if (feedback_.publishReducedHapticRumble(serial, gen, level)) {
        bump(counters_.hapticReducedToRumble);
    }
}

void OutboundAudioRouter::sendWindow(OutboundAudioLane lane, uint32_t serial, AudioLane& state,
                                     const int16_t* frame) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    const int channels = speaker ? AUDIO_SPEAKER_CHANNELS : AUDIO_HAPTIC_CHANNELS;

    if (isDigitalSilence(frame, static_cast<size_t>(AUDIO_FRAME_SAMPLES) *
                                    static_cast<size_t>(channels))) {
        bump(speaker ? counters_.speakerSilenceSuppressed : counters_.hapticSilenceSuppressed);
        return;
    }

    uint8_t packet[MAX_INNER_PAYLOAD_BYTES - AUDIO_WIRE_HEADER_BYTES];
    const size_t bytes = state.encoder->encode(frame, AUDIO_FRAME_SAMPLES, packet, sizeof(packet));
    const uint16_t seq = state.seq++;
    if (bytes == 0U) {
        bump(speaker ? counters_.speakerEncodeFailed : counters_.hapticEncodeFailed);
        return;
    }
    const size_t participant = rxAudioParticipant(serial, speaker ? 0 : 1);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, state.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound && speaker) {
            bump(counters_.speakerSent);
            client_.sendSpeakerAudio(to, ctrlIdx, seq, packet, bytes);
        } else if (read == EndpointRead::Bound) {
            bump(counters_.hapticSent);
            client_.sendHapticAudio(to, ctrlIdx, seq, packet, bytes);
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

bool OutboundAudioRouter::encodeAndSend(OutboundAudioLane lane, uint32_t serial,
                                        const AudioTarget& target, const int16_t* stereo48k,
                                        size_t frames) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    const int channels = speaker ? AUDIO_SPEAKER_CHANNELS : AUDIO_HAPTIC_CHANNELS;
    AudioLane& state = audioLane(lane, serial, target.gen);
    if (!state.encoder) {
        auto& staged = speaker ? stagedSpeakerEnc_[serial] : stagedHapticEnc_[serial];
        state.encoder.reset(staged.exchange(nullptr, std::memory_order_acq_rel));
    }
    if (!state.encoder && audioCodecs_ != nullptr) {
        state.encoder =
            speaker ? audioCodecs_->makeSpeakerEncoder() : audioCodecs_->makeHapticEncoder();
    }
    if (!state.encoder) return true;

    const size_t frameSamples = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * channels;
    size_t consumed = 0;

    if (state.pendingCount > 0) {
        const size_t need = frameSamples - state.pendingCount;
        const size_t offered = frames * channels;
        const size_t take = need < offered ? need : offered;
        std::memcpy(state.pending.data() + state.pendingCount, stereo48k, take * sizeof(int16_t));
        state.pendingCount += take;
        consumed = take / channels;
        if (state.pendingCount < frameSamples) return true;
        sendWindow(lane, serial, state, state.pending.data());
        state.pendingCount = 0;
    }

    while (frames - consumed >= static_cast<size_t>(AUDIO_FRAME_SAMPLES)) {
        sendWindow(lane, serial, state, stereo48k + consumed * channels);
        consumed += AUDIO_FRAME_SAMPLES;
    }
    if (consumed < frames) {
        const size_t tailSamples = (frames - consumed) * channels;
        std::memcpy(state.pending.data(), stereo48k + consumed * channels,
                    tailSamples * sizeof(int16_t));
        state.pendingCount = tailSamples;
    }
    return true;
}

AudioStreamCounts OutboundAudioRouter::counts() const noexcept {
    AudioStreamCounts out;
    const MicCounts mic = mic_.counts();
    out.micAccepted = mic.accepted;
    out.micDropped = counters_.micDropped.load(std::memory_order_relaxed);
    out.micLate = mic.late;
    out.micDecoded = mic.decoded;
    out.micFecRecovered = mic.fecRecovered;
    out.micConcealed = mic.concealed;
    out.speakerSent = counters_.speakerSent.load(std::memory_order_relaxed);
    out.speakerSilenceSuppressed =
        counters_.speakerSilenceSuppressed.load(std::memory_order_relaxed);
    out.speakerEncodeFailed = counters_.speakerEncodeFailed.load(std::memory_order_relaxed);
    out.hapticSent = counters_.hapticSent.load(std::memory_order_relaxed);
    out.hapticSilenceSuppressed =
        counters_.hapticSilenceSuppressed.load(std::memory_order_relaxed);
    out.hapticEncodeFailed = counters_.hapticEncodeFailed.load(std::memory_order_relaxed);
    out.hapticReducedToRumble = counters_.hapticReducedToRumble.load(std::memory_order_relaxed);
    return out;
}

#ifdef SATELLITE_BUILD_TESTS
void OutboundAudioRouter::setLaneSeqForTest(OutboundAudioLane lane, uint32_t serial, uint32_t gen,
                                            uint16_t seq) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    AudioLane& state = audioLane(lane, serial, gen);
    state.seq = seq;
}
#endif

} // namespace satellite::session
