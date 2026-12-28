// SPDX-License-Identifier: MIT
// A FramePage as two processes share it: the driver writes the newest-frame word, the end and the
// slots while the host reads them, so every read and write of them is atomic.
#pragma once

#include "core/screen/satdisplay_protocol.h"

#include <atomic>
#include <cstdint>
#include <optional>

namespace satdisplay {

inline std::optional<LatestFrame> loadLatest(FramePage& page) {
    return unpackLatest(
        std::atomic_ref<std::uint64_t>(page.latest).load(std::memory_order_acquire));
}

inline void storeLatest(FramePage& page, const LatestFrame frame) {
    std::atomic_ref<std::uint64_t>(page.latest).store(packLatest(frame), std::memory_order_release);
}

inline std::optional<RingEnd> loadEnd(FramePage& page) {
    return ringEndOf(std::atomic_ref<std::uint32_t>(page.ended).load(std::memory_order_acquire));
}

inline bool endPage(FramePage& page, const RingEnd why) {
    std::uint32_t live = wire(RingEnd::Live);
    return why != RingEnd::Live &&
           std::atomic_ref<std::uint32_t>(page.ended)
               .compare_exchange_strong(live, wire(why), std::memory_order_acq_rel);
}

// A slot is written and read only by whoever holds its keyed mutex.
inline void storeSlot(FrameSlot& slot, const FrameSlot& value) {
    std::atomic_ref<std::uint64_t>(slot.sequence).store(value.sequence, std::memory_order_relaxed);
    std::atomic_ref<std::uint64_t>(slot.acquiredQpc)
        .store(value.acquiredQpc, std::memory_order_relaxed);
    std::atomic_ref<std::uint64_t>(slot.presentQpc)
        .store(value.presentQpc, std::memory_order_relaxed);
    std::atomic_ref<std::uint64_t>(slot.frameNumber)
        .store(value.frameNumber, std::memory_order_relaxed);
    std::atomic_ref<std::uint32_t>(slot.colorSpace)
        .store(value.colorSpace, std::memory_order_relaxed);
    std::atomic_ref<std::uint16_t>(slot.sdrWhiteNits)
        .store(value.sdrWhiteNits, std::memory_order_relaxed);
    std::atomic_ref<std::uint16_t>(slot.peakNits).store(value.peakNits, std::memory_order_relaxed);
}

inline FrameSlot loadSlot(FrameSlot& slot) {
    return FrameSlot{
        std::atomic_ref<std::uint64_t>(slot.sequence).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint64_t>(slot.acquiredQpc).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint64_t>(slot.presentQpc).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint64_t>(slot.frameNumber).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint32_t>(slot.colorSpace).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint16_t>(slot.sdrWhiteNits).load(std::memory_order_relaxed),
        std::atomic_ref<std::uint16_t>(slot.peakNits).load(std::memory_order_relaxed)};
}

} // namespace satdisplay
