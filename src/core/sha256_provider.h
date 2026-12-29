// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string_view>

namespace satellite {

using Sha256ChunksFn = std::array<uint8_t, 32> (*)(std::span<const std::string_view>) noexcept;

namespace detail {
inline std::atomic<Sha256ChunksFn>& sha256ProviderSlot() noexcept {
    static std::atomic<Sha256ChunksFn> slot{nullptr};
    return slot;
}
} // namespace detail

inline void setSha256Provider(Sha256ChunksFn fn) noexcept {
    detail::sha256ProviderSlot().store(fn, std::memory_order_release);
}

inline Sha256ChunksFn sha256Provider() noexcept {
    return detail::sha256ProviderSlot().load(std::memory_order_acquire);
}

} // namespace satellite
