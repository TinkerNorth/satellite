// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

namespace satellite {

// Bounded per-IP + global exponential backoff (2, 4, 8, 16, 32, 60 s).
class PairingBackoffTable {
  public:
    using TimePoint = std::chrono::steady_clock::time_point;
    static constexpr size_t MAX_TRACKED_IPS = 64;
    static constexpr std::array<int, 6> SCHEDULE_SEC = {2, 4, 8, 16, 32, 60};

    static int ceilSecondsRemaining(TimePoint until, TimePoint now) noexcept {
        if (now >= until) return 0;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count();
        return static_cast<int>((ms + 999) / 1000);
    }

    int globalRetryAfterSec(TimePoint now) const noexcept {
        return ceilSecondsRemaining(globalUntil_, now);
    }

    int retryAfterSec(std::string_view clientIp, TimePoint now) const {
        int waitSec = globalRetryAfterSec(now);
        if (!clientIp.empty()) {
            const auto it = byIp_.find(std::string(clientIp));
            if (it != byIp_.end()) {
                waitSec = std::max(waitSec, ceilSecondsRemaining(it->second.until, now));
            }
        }
        return waitSec;
    }

    int recordFailure(std::string_view clientIp, TimePoint now) {
        const int globalSec = durationForFails(++globalFails_);
        const TimePoint globalUntil = now + std::chrono::seconds(globalSec);
        if (globalUntil > globalUntil_) globalUntil_ = globalUntil;

        int effectiveSec = globalSec;
        if (!clientIp.empty()) {
            const std::string key(clientIp);
            if (byIp_.size() >= MAX_TRACKED_IPS && !byIp_.contains(key)) {
                auto oldest =
                    std::min_element(byIp_.begin(), byIp_.end(), [](const auto& a, const auto& b) {
                        return a.second.until < b.second.until;
                    });
                byIp_.erase(oldest);
            }
            Entry& entry = byIp_[key];
            const int ipSec = durationForFails(++entry.fails);
            entry.until = now + std::chrono::seconds(ipSec);
            effectiveSec = std::max(effectiveSec, ipSec);
        }
        return effectiveSec;
    }

    void recordSuccess(std::string_view clientIp) {
        globalFails_ = 0;
        globalUntil_ = {};
        if (!clientIp.empty()) byIp_.erase(std::string(clientIp));
    }

    void backdate(std::chrono::seconds delta) {
        globalUntil_ -= delta;
        for (auto& [ip, entry] : byIp_) {
            (void)ip;
            entry.until -= delta;
        }
    }

    size_t trackedIpCount() const noexcept { return byIp_.size(); }

  private:
    struct Entry {
        int fails = 0;
        TimePoint until{};
    };

    static int durationForFails(int fails) noexcept {
        if (fails <= 0) return 0;
        const size_t idx =
            std::min<size_t>(static_cast<size_t>(fails - 1), SCHEDULE_SEC.size() - 1);
        return SCHEDULE_SEC[idx];
    }

    int globalFails_ = 0;
    TimePoint globalUntil_{};
    std::unordered_map<std::string, Entry> byIp_;
};

} // namespace satellite
