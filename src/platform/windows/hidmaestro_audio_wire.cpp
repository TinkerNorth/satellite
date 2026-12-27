// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hidmaestro_audio_wire.h"

#include <atomic>
#include <cstring>

namespace satellite {
namespace hidmaestro {

namespace {

uint32_t loadAtomicU32(const uint8_t* p, std::memory_order order) noexcept {
    if ((reinterpret_cast<uintptr_t>(p) & (alignof(uint32_t) - 1U)) == 0U) {
        return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(p)))
            .load(order);
    }
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    std::atomic_thread_fence(std::memory_order_acquire);
    return v;
}

void storeAtomicU32(uint8_t* p, uint32_t v, std::memory_order order) noexcept {
    if ((reinterpret_cast<uintptr_t>(p) & (alignof(uint32_t) - 1U)) == 0U) {
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p)).store(v, order);
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(p, &v, sizeof(v));
}

uint32_t loadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint16_t loadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void storeU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void storeU16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }

} // namespace

uint32_t audioRingHead(const uint8_t* section) {
    return loadAtomicU32(section, std::memory_order_acquire);
}

bool writeAudioSlot(uint8_t* section, uint32_t serial, uint16_t seq, const int16_t* pcm,
                    uint16_t sampleCount) {
    if (sampleCount > AUDIO_SLOT_SAMPLE_CAPACITY) return false;

    // Reserve first, so a reader that wakes early sees the slot as claimed and
    // unpublished rather than as the previous lap's still-valid batch.
    const uint32_t next = loadAtomicU32(section, std::memory_order_relaxed) + 1U;
    storeAtomicU32(section, next, std::memory_order_release);

    uint8_t* slot = section + AUDIO_RING_HEADER_SIZE +
                    static_cast<size_t>((next - 1) % AUDIO_RING_SLOTS) * AUDIO_SLOT_SIZE;

    // Zero marks "in progress": no published batch ever carries sequence 0, so
    // a reader mid-write reads a value that matches no expectation and retries.
    storeAtomicU32(slot + AUDIO_SLOT_SEQNO_OFFSET, 0U, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    storeU32(slot + AUDIO_SLOT_SERIAL_OFFSET, serial);
    storeU16(slot + AUDIO_SLOT_SEQ_OFFSET, seq);
    storeU16(slot + AUDIO_SLOT_SAMPLES_OFFSET, sampleCount);
    if (sampleCount > 0) {
        std::memcpy(slot + AUDIO_SLOT_DATA_OFFSET, pcm,
                    static_cast<size_t>(sampleCount) * sizeof(int16_t));
    }

    storeAtomicU32(slot + AUDIO_SLOT_SEQNO_OFFSET, next, std::memory_order_release);
    return true;
}

bool readNextAudioSlot(const uint8_t* section, uint32_t& lastSeq, AudioPacket& out) {
    const uint32_t head = loadAtomicU32(section, std::memory_order_acquire);
    if (head == lastSeq) return false;

    uint32_t nextSeq = lastSeq + 1;
    if (head > nextSeq + static_cast<uint32_t>(AUDIO_RING_SLOTS) - 1) {
        nextSeq = head - static_cast<uint32_t>(AUDIO_RING_SLOTS) + 1;
    }

    const uint8_t* slot = section + AUDIO_RING_HEADER_SIZE +
                          static_cast<size_t>((nextSeq - 1) % AUDIO_RING_SLOTS) * AUDIO_SLOT_SIZE;

    for (int retries = 0; retries < 4; ++retries) {
        const uint32_t seqBefore =
            loadAtomicU32(slot + AUDIO_SLOT_SEQNO_OFFSET, std::memory_order_acquire);
        if (seqBefore != nextSeq) return false;

        out.serial = loadU32(slot + AUDIO_SLOT_SERIAL_OFFSET);
        out.seq = loadU16(slot + AUDIO_SLOT_SEQ_OFFSET);
        uint16_t samples = loadU16(slot + AUDIO_SLOT_SAMPLES_OFFSET);
        if (samples > AUDIO_SLOT_SAMPLE_CAPACITY) {
            samples = static_cast<uint16_t>(AUDIO_SLOT_SAMPLE_CAPACITY);
        }
        out.sampleCount = samples;
        if (samples > 0) {
            std::memcpy(out.data, slot + AUDIO_SLOT_DATA_OFFSET,
                        static_cast<size_t>(samples) * sizeof(int16_t));
        }

        std::atomic_thread_fence(std::memory_order_acquire);
        if (loadAtomicU32(slot + AUDIO_SLOT_SEQNO_OFFSET, std::memory_order_acquire) == seqBefore) {
            lastSeq = nextSeq;
            return true;
        }
    }
    return false;
}

} // namespace hidmaestro
} // namespace satellite
