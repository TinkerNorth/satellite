// SPDX-License-Identifier: LGPL-3.0-or-later
// A test that does not end says where it is, on a machine nobody can reach: after 90
// seconds the case it is in and the main thread's stack go to stderr, and the process ends
// as a failure, before CTest's limit would cut it off without a word.
#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace satellite::test {

// Parses SATELLITE_TEST_STUCK_AFTER_MS: non-negative decimal milliseconds, 0 for no watch,
// and the default (90 s) for absent or non-numeric values.
std::chrono::milliseconds parseStuckAfterMs(std::optional<std::string_view> value) noexcept;

// Which case runs now, and since when. Any thread, and no lock: the watch reads it while
// the test goes on.
void caseStarted(const std::string& name) noexcept;

// While one lives, the thread that made it is watched. SATELLITE_TEST_STUCK_AFTER_MS sets
// another time, for a build that a checker slows down; 0 is no watch. On Windows it also
// turns off what would hold a crashed test open: the system's dialogs and its reports.
class Watch {
  public:
    explicit Watch(const char* testName);
    ~Watch();
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;

  private:
    void run(std::chrono::milliseconds limit);

    const char* testName_;
    std::mutex mutex_;
    std::condition_variable over_;
    bool isOver_ = false;
    std::thread thread_;
};

} // namespace satellite::test
