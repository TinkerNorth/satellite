// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/patient_start.h"
#include "test_util.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using satellite::app::PatientStart;
using Step = PatientStart::Step;

constexpr auto SOON = 5s; // far more than any of it takes

// What was called, in order, and on whose thread.
class Calls {
  public:
    // One that has to wait until its call number `startsAt`.
    Step step(const char* name, int startsAt) {
        return [this, name, startsAt, calls = 0]() mutable {
            const std::lock_guard<std::mutex> lk(mtx_);
            names_.emplace_back(name);
            isOnCallersThread_ = isOnCallersThread_ && std::this_thread::get_id() == caller_;
            changed_.notify_all();
            return ++calls >= startsAt;
        };
    }

    std::vector<std::string> names() const {
        const std::lock_guard<std::mutex> lk(mtx_);
        return names_;
    }

    bool isOnCallersThread() const {
        const std::lock_guard<std::mutex> lk(mtx_);
        return isOnCallersThread_;
    }

    bool waitFor(size_t calls) {
        std::unique_lock<std::mutex> lk(mtx_);
        return changed_.wait_for(lk, SOON, [&] { return names_.size() >= calls; });
    }

  private:
    const std::thread::id caller_ = std::this_thread::get_id();
    mutable std::mutex mtx_;
    std::condition_variable changed_;
    std::vector<std::string> names_;
    bool isOnCallersThread_ = true;
};

using Names = std::vector<std::string>;

void testNothingHasToWait() {
    TEST("where nothing has to wait, each is started once, in order, before start() returns");
    Calls calls;
    PatientStart starts({calls.step("a", 1), calls.step("b", 1), calls.step("c", 1)});
    starts.start();
    EXPECT(calls.names() == (Names{"a", "b", "c"}));
    EXPECT(calls.isOnCallersThread());
    starts.nudge();
    starts.stop();
    EXPECT_EQ(calls.names().size(), size_t{3});
}

void testOnlyWhatHasToWaitIsTriedAgain() {
    TEST("one that has to wait holds nobody else up, and it alone is tried again");
    Calls calls;
    PatientStart starts({calls.step("a", 1), calls.step("waits", 3), calls.step("c", 1)});
    starts.start();
    EXPECT(calls.names() == (Names{"a", "waits", "c"}));
    EXPECT(calls.waitFor(5));
    EXPECT(calls.names() == (Names{"a", "waits", "c", "waits", "waits"}));
    EXPECT(!calls.isOnCallersThread());
}

void testNudge() {
    TEST("a nudge has it tried at once");
    Calls calls;
    PatientStart starts({calls.step("waits", 20)});
    starts.start();
    // Left alone, 19 more would take over seven minutes.
    for (size_t done = 1; done < 20; ++done) {
        starts.nudge();
        EXPECT(calls.waitFor(done + 1));
    }
}

void testStop() {
    TEST("stop() waits for the one that is being started, and none is started after it");
    std::atomic<int> calls{0};
    std::atomic<bool> isInside{false};
    PatientStart starts({[&] {
        if (++calls == 1) return false;
        isInside = true;
        std::this_thread::sleep_for(50ms);
        isInside = false;
        return false;
    }});
    starts.start();
    starts.nudge();
    while (!isInside) std::this_thread::yield();
    starts.stop();
    EXPECT(!isInside);
    const int then = calls;
    starts.nudge();
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(calls.load(), then);
    starts.stop();
}

} // namespace

int main() {
    return satellite::test::runMain("test_patient_start", [] {
        testNothingHasToWait();
        testOnlyWhatHasToWaitIsTriedAgain();
        testNudge();
        testStop();
    });
}
