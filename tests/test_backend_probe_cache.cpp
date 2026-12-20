// SPDX-License-Identifier: LGPL-3.0-or-later

// core/backend_probe_cache: TTL hit/miss semantics, explicit invalidation,
// probe-outside-lock reentrancy, and mid-probe invalidation epoch guard.
#include "core/backend_probe_cache.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "test_util.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using satellite::BACKEND_PROBE_CACHE_TTL;
using satellite::TimedProbeCache;

namespace {

void testTtlHitAndExpiry() {
    TEST("backend probe cache: hits within TTL and re-probes at expiry");
    EXPECT_EQ(BACKEND_PROBE_CACHE_TTL.count(), 15);

    TimedProbeCache<int> cache(std::chrono::milliseconds(15000));
    int calls = 0;
    auto probe = [&calls] { return ++calls * 10; };

    const Clock::time_point t0 = Clock::now();
    EXPECT_EQ(cache.get(probe, t0), 10);
    EXPECT_EQ(calls, 1);

    EXPECT_EQ(cache.get(probe, t0 + 1ms), 10);
    EXPECT_EQ(cache.get(probe, t0 + 14999ms), 10);
    EXPECT_EQ(calls, 1);

    EXPECT_EQ(cache.get(probe, t0 + 15000ms), 20);
    EXPECT_EQ(calls, 2);

    EXPECT_EQ(cache.get(probe, t0 + 20000ms), 20);
    EXPECT_EQ(calls, 2);
}

void testExplicitInvalidation() {
    TEST("backend probe cache: invalidate forces an immediate fresh probe");
    TimedProbeCache<int> cache(std::chrono::milliseconds(15000));
    int calls = 0;
    auto probe = [&calls] { return ++calls; };

    const Clock::time_point t0 = Clock::now();
    EXPECT_EQ(cache.get(probe, t0), 1);
    EXPECT_EQ(cache.get(probe, t0), 1);

    cache.invalidate();
    EXPECT_EQ(cache.get(probe, t0), 2);
    EXPECT_EQ(calls, 2);
}

void testConcurrentInvalidationRejectsStaleProbe() {
    TEST("backend probe cache: invalidation mid-probe prevents caching the stale result");
    TimedProbeCache<int> cache(std::chrono::milliseconds(15000));
    std::mutex gateMtx;
    std::condition_variable gateCv;
    bool inProbe = false;
    bool releaseProbe = false;
    std::atomic<int> calls{0};

    const Clock::time_point t0 = Clock::now();
    int firstResult = 0;
    std::thread reader([&] {
        firstResult = cache.get(
            [&] {
                const int id = calls.fetch_add(1) + 1;
                {
                    std::lock_guard<std::mutex> lk(gateMtx);
                    inProbe = true;
                }
                gateCv.notify_all();
                std::unique_lock<std::mutex> lk(gateMtx);
                gateCv.wait(lk, [&] { return releaseProbe; });
                return id * 100;
            },
            t0);
    });

    {
        std::unique_lock<std::mutex> lk(gateMtx);
        gateCv.wait(lk, [&] { return inProbe; });
    }
    // Must not deadlock (probe runs outside the cache mutex) and must bump
    // epoch_ so the in-flight probe cannot populate the cache on completion.
    cache.invalidate();
    {
        std::lock_guard<std::mutex> lk(gateMtx);
        releaseProbe = true;
    }
    gateCv.notify_all();
    reader.join();

    EXPECT_EQ(firstResult, 100);
    EXPECT_EQ(calls.load(), 1);

    // Because invalidation happened mid-probe, the next get() must re-probe.
    const int secondResult = cache.get([&] { return (calls.fetch_add(1) + 1) * 100; }, t0 + 1ms);
    EXPECT_EQ(secondResult, 200);
    EXPECT_EQ(calls.load(), 2);

    // Subsequent call within TTL now hits the freshly cached value.
    const int thirdResult = cache.get([&] { return (calls.fetch_add(1) + 1) * 100; }, t0 + 2ms);
    EXPECT_EQ(thirdResult, 200);
    EXPECT_EQ(calls.load(), 2);
}

void testSlowerConcurrentMissDoesNotOverwriteNewerResult() {
    TEST("backend probe cache: a slower concurrent miss never overwrites a newer cached result");
    TimedProbeCache<int> cache(std::chrono::milliseconds(15000));
    std::mutex gateMtx;
    std::condition_variable gateCv;
    bool slowInProbe = false;
    bool releaseSlow = false;

    const Clock::time_point t0 = Clock::now();
    int slowResult = 0;
    std::thread slowReader([&] {
        slowResult = cache.get(
            [&] {
                {
                    std::lock_guard<std::mutex> lk(gateMtx);
                    slowInProbe = true;
                }
                gateCv.notify_all();
                std::unique_lock<std::mutex> lk(gateMtx);
                gateCv.wait(lk, [&] { return releaseSlow; });
                return 111;
            },
            t0);
    });

    {
        std::unique_lock<std::mutex> lk(gateMtx);
        gateCv.wait(lk, [&] { return slowInProbe; });
    }

    // A faster miss finishes and stores 222 while slowReader is still running.
    const int fastResult = cache.get([] { return 222; }, t0 + 1ms);
    EXPECT_EQ(fastResult, 222);

    {
        std::lock_guard<std::mutex> lk(gateMtx);
        releaseSlow = true;
    }
    gateCv.notify_all();
    slowReader.join();

    EXPECT_EQ(slowResult, 111);
    // Cache must retain the newer 222 result, not the slower stale 111.
    EXPECT_EQ(cache.get([] { return 999; }, t0 + 2ms), 222);
}

} // namespace

int main() {
    return satellite::test::runMain("test_backend_probe_cache", [] {
        testTtlHitAndExpiry();
        testExplicitInvalidation();
        testConcurrentInvalidationRejectsStaleProbe();
        testSlowerConcurrentMissDoesNotOverwriteNewerResult();
    });
}
