// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core lock-free display geometry table for per-display absolute pointer
// projection (SAT-P0-5). Published on cold display topology refreshes and read
// wait-free (bounded seqlock) on ThreadRole::Pointer with zero locks and zero
// heap allocations.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <string_view>
#include <type_traits>

namespace satellite::screen {

inline constexpr size_t MAX_DISPLAY_RECT_ENTRIES = 12U;

// Deterministic 32-bit FNV-1a key for display identifiers (e.g. "\\\\.\\DISPLAY1",
// "virtual:<uuid>", or CGDirectDisplayID string). Key 0 means "primary display".
inline constexpr uint32_t displayKeyFromId(std::string_view id) noexcept {
    if (id.empty()) return 0U;
    uint32_t h = 2166136261U;
    for (const char ch : id) {
        h ^= static_cast<uint8_t>(ch);
        h *= 16777619U;
    }
    return h == 0U ? 1U : h;
}

struct DisplayRectEntry {
    uint32_t displayKey = 0;
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool primary = false;
};

struct DisplayTopologySnapshot {
    int32_t vdeskLeft = 0;
    int32_t vdeskTop = 0;
    int32_t vdeskWidth = 0;
    int32_t vdeskHeight = 0;
    uint32_t count = 0;
    std::array<DisplayRectEntry, MAX_DISPLAY_RECT_ENTRIES> entries{};

    void recomputeVirtualDesktopBounds() noexcept {
        if (count == 0U) {
            vdeskLeft = 0;
            vdeskTop = 0;
            vdeskWidth = 0;
            vdeskHeight = 0;
            return;
        }
        const size_t n = std::min<size_t>(count, entries.size());
        int32_t minX = entries[0].left;
        int32_t minY = entries[0].top;
        int32_t maxX = entries[0].left + std::max<int32_t>(entries[0].width, 0);
        int32_t maxY = entries[0].top + std::max<int32_t>(entries[0].height, 0);
        for (size_t i = 1U; i < n; ++i) {
            const DisplayRectEntry& e = entries[i];
            if (e.width <= 0 || e.height <= 0) continue;
            minX = std::min(minX, e.left);
            minY = std::min(minY, e.top);
            maxX = std::max(maxX, e.left + e.width);
            maxY = std::max(maxY, e.top + e.height);
        }
        vdeskLeft = minX;
        vdeskTop = minY;
        vdeskWidth = std::max<int32_t>(maxX - minX, 0);
        vdeskHeight = std::max<int32_t>(maxY - minY, 0);
    }
};

struct DesktopPixel {
    int32_t x = 0;
    int32_t y = 0;
};

struct VirtualDeskNorm {
    uint16_t x = 0;
    uint16_t y = 0;
};

inline constexpr DesktopPixel projectNormToDisplayPixel(const DisplayRectEntry& entry,
                                                        uint16_t xNorm, uint16_t yNorm) noexcept {
    const int64_t spanX = entry.width > 1 ? static_cast<int64_t>(entry.width - 1) : 0;
    const int64_t spanY = entry.height > 1 ? static_cast<int64_t>(entry.height - 1) : 0;
    const int64_t offX = (static_cast<int64_t>(xNorm) * spanX + 32767LL) / 65535LL;
    const int64_t offY = (static_cast<int64_t>(yNorm) * spanY + 32767LL) / 65535LL;
    return DesktopPixel{
        static_cast<int32_t>(static_cast<int64_t>(entry.left) + offX),
        static_cast<int32_t>(static_cast<int64_t>(entry.top) + offY),
    };
}

inline const DisplayRectEntry* findDisplayRect(const DisplayTopologySnapshot& snap,
                                               uint32_t displayKey) noexcept {
    const size_t n = std::min<size_t>(snap.count, snap.entries.size());
    if (n == 0U) return nullptr;
    if (displayKey != 0U) {
        for (size_t i = 0U; i < n; ++i) {
            if (snap.entries[i].displayKey == displayKey && snap.entries[i].width > 0 &&
                snap.entries[i].height > 0) {
                return &snap.entries[i];
            }
        }
    }
    for (size_t i = 0U; i < n; ++i) {
        if (snap.entries[i].primary && snap.entries[i].width > 0 && snap.entries[i].height > 0) {
            return &snap.entries[i];
        }
    }
    for (size_t i = 0U; i < n; ++i) {
        if (snap.entries[i].width > 0 && snap.entries[i].height > 0) return &snap.entries[i];
    }
    return nullptr;
}

inline VirtualDeskNorm projectNormToVirtualDesk(const DisplayTopologySnapshot& snap,
                                                uint32_t displayKey, uint16_t xNorm,
                                                uint16_t yNorm) noexcept {
    const DisplayRectEntry* entry = findDisplayRect(snap, displayKey);
    if (entry == nullptr || snap.vdeskWidth <= 1 || snap.vdeskHeight <= 1) {
        return VirtualDeskNorm{xNorm, yNorm};
    }
    const DesktopPixel px = projectNormToDisplayPixel(*entry, xNorm, yNorm);
    const auto denomX = static_cast<int64_t>(snap.vdeskWidth - 1);
    const auto denomY = static_cast<int64_t>(snap.vdeskHeight - 1);
    const int64_t relX = std::clamp<int64_t>(
        static_cast<int64_t>(px.x) - static_cast<int64_t>(snap.vdeskLeft), 0, denomX);
    const int64_t relY = std::clamp<int64_t>(
        static_cast<int64_t>(px.y) - static_cast<int64_t>(snap.vdeskTop), 0, denomY);
    const int64_t normX = (relX * 65535LL + denomX / 2LL) / denomX;
    const int64_t normY = (relY * 65535LL + denomY / 2LL) / denomY;
    return VirtualDeskNorm{
        static_cast<uint16_t>(std::clamp<int64_t>(normX, 0, 65535LL)),
        static_cast<uint16_t>(std::clamp<int64_t>(normY, 0, 65535LL)),
    };
}

class alignas(64) LockFreeDisplayRectTable {
  public:
    static_assert(std::is_trivially_copyable_v<DisplayTopologySnapshot>);
    static constexpr size_t WORD_COUNT =
        (sizeof(DisplayTopologySnapshot) + sizeof(uint64_t) - 1U) / sizeof(uint64_t);

    void publish(const DisplayTopologySnapshot& next) noexcept {
        std::array<uint64_t, WORD_COUNT> packed{};
        std::memcpy(packed.data(), &next, sizeof(next));
        // Cold-path writer serialization without a TrackedMutex (zero lock budget).
        uint64_t expected = 0ULL;
        int spins = 0;
        while (!writerBusy_.compare_exchange_weak(expected, 1ULL, std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
            expected = 0ULL;
            if (++spins >= 64) {
                spins = 0;
                std::this_thread::yield();
            }
        }
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1U, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        for (size_t i = 0U; i < WORD_COUNT; ++i) {
            words_[i].store(packed[i], std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2U, std::memory_order_release);
        writerBusy_.store(0ULL, std::memory_order_release);
    }

    bool read(DisplayTopologySnapshot& out) const noexcept {
        std::array<uint64_t, WORD_COUNT> packed{};
        for (int attempt = 0; attempt < 8; ++attempt) {
            const uint64_t before = seq_.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            for (size_t i = 0U; i < WORD_COUNT; ++i) {
                packed[i] = words_[i].load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == before) {
                std::memcpy(static_cast<void*>(&out), packed.data(), sizeof(out));
                return true;
            }
        }
        return false;
    }

    void clear() noexcept {
        static_cast<void>(tailPad_[0]);
        publish(DisplayTopologySnapshot{});
    }

  private:
    static constexpr size_t RAW_BYTES = (2U + WORD_COUNT) * sizeof(uint64_t);
    static constexpr size_t TAIL_PAD_BYTES = (64U - (RAW_BYTES % 64U)) % 64U;

    std::atomic<uint64_t> seq_{0};
    std::atomic<uint64_t> writerBusy_{0};
    std::array<std::atomic<uint64_t>, WORD_COUNT> words_{};
    std::array<uint8_t, TAIL_PAD_BYTES == 0U ? 64U : TAIL_PAD_BYTES> tailPad_{};
};

static_assert(sizeof(LockFreeDisplayRectTable) % 64U == 0U);

inline LockFreeDisplayRectTable& globalDisplayRectTable() noexcept {
    static LockFreeDisplayRectTable instance;
    return instance;
}

} // namespace satellite::screen
