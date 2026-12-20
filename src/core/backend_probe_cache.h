// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>

namespace satellite {

inline constexpr auto BACKEND_PROBE_CACHE_TTL = std::chrono::seconds(15);

// Thread-safe TTL cache with explicit invalidation for expensive OS driver/PnP
// probes (e.g. Windows SetupDi + ViGEmBus CreateFile). Runs the probe outside
// the mutex so slow kernel calls never block concurrent readers or invalidation;
// an invalidation that lands mid-probe prevents the stale result from caching.
template <typename T> class TimedProbeCache {
  public:
    explicit TimedProbeCache(std::chrono::milliseconds ttl = BACKEND_PROBE_CACHE_TTL) noexcept
        : ttl_(ttl) {}

    template <typename ProbeFn>
    T get(ProbeFn&& probe,
          std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        uint64_t seenEpoch = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (value_.has_value() && now >= cachedAt_ && (now - cachedAt_) < ttl_) {
                return *value_;
            }
            seenEpoch = epoch_;
        }
        T fresh = probe();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (epoch_ == seenEpoch && (!value_.has_value() || now >= cachedAt_)) {
                ++epoch_;
                value_ = fresh;
                cachedAt_ = now;
            }
        }
        return fresh;
    }

    void invalidate() {
        std::lock_guard<std::mutex> lk(mtx_);
        ++epoch_;
        value_.reset();
    }

  private:
    const std::chrono::milliseconds ttl_;
    mutable std::mutex mtx_;
    std::optional<T> value_;
    std::chrono::steady_clock::time_point cachedAt_{};
    uint64_t epoch_ = 0;
};

} // namespace satellite
