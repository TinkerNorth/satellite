// SPDX-License-Identifier: LGPL-3.0-or-later
// Never ends, so that CTest can hold tests/test_watch.h to what it promises: with
// --waiting it sleeps, without it computes.
#include "test_util.h"

#include <atomic>
#include <string_view>
#include <thread>

#ifdef _MSC_VER
#define TEST_NOT_INLINED __declspec(noinline)
#else
#define TEST_NOT_INLINED __attribute__((noinline))
#endif

namespace satellite::test {

std::atomic<bool> toldToEnd{false};

TEST_NOT_INLINED void computesForEver() {
    while (!toldToEnd.load(std::memory_order_relaxed)) g_pass = (g_pass + 1) % 1000;
    std::printf("told to end\n");
}

TEST_NOT_INLINED void waitsForEver() {
    while (!toldToEnd) std::this_thread::sleep_for(std::chrono::hours(1));
    std::printf("told to end\n");
}

} // namespace satellite::test

int main(int argc, char** argv) {
    const bool waiting = argc > 1 && std::string_view(argv[1]) == "--waiting";
    return satellite::test::runMain("test_stuck_on_purpose", [waiting] {
        TEST("a case that ended");
        EXPECT(true);
        TEST("a case that never ends");
        if (waiting) satellite::test::waitsForEver();
        satellite::test::computesForEver();
    });
}
