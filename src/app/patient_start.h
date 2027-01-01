// SPDX-License-Identifier: LGPL-3.0-or-later
// What Satellite starts with. Some of it may have to wait, for settings or a certificate that
// cannot be read at the moment.
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace satellite::app {

class PatientStart {
  public:
    // Starts one thing. False where that has to wait: it is called again later.
    using Step = std::function<bool()>;

    explicit PatientStart(std::vector<Step> steps) : left_(std::move(steps)) {}
    ~PatientStart() { stop(); }
    PatientStart(const PatientStart&) = delete;
    PatientStart& operator=(const PatientStart&) = delete;

    // Calls each step once, in order, and those that have to wait again and again, on a thread of
    // their own.
    void start();
    // Calls them now.
    void nudge();
    // None is called any more once it returns.
    void stop();

  private:
    bool isAllStarted();
    void keepStarting();

    std::vector<Step> left_;
    std::mutex mtx_;
    std::condition_variable changed_;
    bool isNudged_ = false;
    bool isStopped_ = false;
    std::thread thread_;
};

} // namespace satellite::app
