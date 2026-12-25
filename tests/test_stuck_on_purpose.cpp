// SPDX-License-Identifier: LGPL-3.0-or-later
// Never ends (except --multi-case), so CTest can hold tests/test_watch.h to what it
// promises: spinning, waiting, holding stdout, holding stderr, and per-case reset.
#include "test_util.h"
#include "test_watch.h"

#include <atomic>
#include <cstdio>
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

void lockStream(FILE* stream) {
#ifdef _WIN32
    _lock_file(stream);
#else
    flockfile(stream);
#endif
}

TEST_NOT_INLINED void holdsStdoutForEver() {
    lockStream(stdout);
    waitsForEver();
    std::printf("unlocked stdout\n");
}

TEST_NOT_INLINED void holdsStderrForEver() {
    lockStream(stderr);
    waitsForEver();
    std::printf("unlocked stderr\n");
}

} // namespace satellite::test

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? std::string_view(argv[1]) : std::string_view{};
    if (mode == "--multi-case") {
        return satellite::test::runMain("test_stuck_on_purpose", [] {
            TEST("parseStuckAfterMs rejects non-numeric and keeps default");
            EXPECT_EQ(satellite::test::parseStuckAfterMs(std::nullopt).count(), 90'000LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("").count(), 90'000LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("bogus").count(), 90'000LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("-5").count(), 90'000LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("10ms").count(), 90'000LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("0").count(), 0LL);
            EXPECT_EQ(satellite::test::parseStuckAfterMs("300").count(), 300LL);
            // Four cases of 150 ms each = 600 ms total (> 300 ms limit), each under 300 ms.
            for (int i = 0; i < 4; i++) {
                TEST("a short case under the per-case limit");
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                EXPECT(true);
            }
        });
    }
    return satellite::test::runMain("test_stuck_on_purpose", [mode] {
        TEST("a case that ended");
        EXPECT(true);
        TEST("a case that never ends");
        if (mode == "--waiting") satellite::test::waitsForEver();
        if (mode == "--holds-stdout") satellite::test::holdsStdoutForEver();
        if (mode == "--holds-stderr") satellite::test::holdsStderrForEver();
        satellite::test::computesForEver();
    });
}
