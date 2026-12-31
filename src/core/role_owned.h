// SPDX-License-Identifier: LGPL-3.0-or-later

// A value one thread owns, by that thread's role. Lock-stats builds count every
// use from another role, and tests/test_lock_laws.cpp holds the count at zero;
// other builds compile to the value.
#pragma once

#include "core/tracked_mutex.h"

#include <atomic>
#include <cstdint>
#include <utility>

namespace satellite {

#ifdef SATELLITE_LOCK_STATS
inline std::atomic<uint64_t> foreignRoleUses{0};
inline void noteRoleUse(ThreadRole owner) noexcept {
    if (lockstats::detail::threadState.role != owner) {
        foreignRoleUses.fetch_add(1, std::memory_order_relaxed);
    }
}
#else
inline void noteRoleUse(ThreadRole) noexcept {}
#endif

template <typename T, ThreadRole OWNER> class RoleOwned {
  public:
    RoleOwned() = default;
    template <typename... Args>
        requires(sizeof...(Args) > 0)
    explicit RoleOwned(std::in_place_t, Args&&... args) : value_(std::forward<Args>(args)...) {}

    // On the owner's thread only. Making and destroying it are the maker's.
    T& get() noexcept {
        noteRoleUse(OWNER);
        return value_;
    }

  private:
    T value_;
};

} // namespace satellite
