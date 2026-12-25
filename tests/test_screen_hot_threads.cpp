// SPDX-License-Identifier: LGPL-3.0-or-later
// The two threads of the media lane allocate nothing, free nothing and log nothing
// while a stream is in full flow: counted, on those threads, under the whole of the
// screen's host with real sockets, loss, repairs and sound.
#include "screen_host_fixture.h"

#include <cstdlib>
#include <new>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||                         \
    __has_feature(memory_sanitizer)
#define TEST_UNDER_SANITIZER 1
#endif
#endif

namespace {

using satellite::screen::test::LaneThread;
using satellite::screen::test::laneThread;

std::atomic<bool> counting{false};
std::atomic<uint64_t> heapCalls{0};

void countHeap() noexcept {
    if (laneThread != LaneThread::None && counting.load(std::memory_order_relaxed)) {
        heapCalls.fetch_add(1, std::memory_order_relaxed);
    }
}

void* plain(size_t bytes) noexcept {
    countHeap();
    return std::malloc(bytes == 0 ? 1 : bytes);
}

void* aligned(size_t bytes, std::align_val_t alignment) noexcept {
    countHeap();
    const auto to = static_cast<size_t>(alignment);
#ifdef _WIN32
    return _aligned_malloc(bytes == 0 ? 1 : bytes, to);
#else
    void* out = nullptr;
    return posix_memalign(&out, std::max(to, sizeof(void*)), bytes == 0 ? 1 : bytes) == 0 ? out
                                                                                          : nullptr;
#endif
}

void* orThrow(void* memory) {
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}

// These two are the pair: new is malloc here, so delete is free. Called where the
// compiler cannot look inside, or it sees a new meet a free and calls it a mistake.
void (*volatile const giveBack)(void*) = std::free;

void freePlain(void* memory) noexcept {
    if (memory != nullptr) countHeap();
    giveBack(memory);
}

void freeAligned(void* memory) noexcept {
    if (memory != nullptr) countHeap();
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

} // namespace

// Every form the language has: what is left out here is a call nobody counts.
void* operator new(size_t sz) { return orThrow(plain(sz)); }
void* operator new[](size_t sz) { return orThrow(plain(sz)); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return plain(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return plain(sz); }
void* operator new(size_t sz, std::align_val_t a) { return orThrow(aligned(sz, a)); }
void* operator new[](size_t sz, std::align_val_t a) { return orThrow(aligned(sz, a)); }
void* operator new(size_t sz, std::align_val_t a, const std::nothrow_t&) noexcept {
    return aligned(sz, a);
}
void* operator new[](size_t sz, std::align_val_t a, const std::nothrow_t&) noexcept {
    return aligned(sz, a);
}
void operator delete(void* p) noexcept { freePlain(p); }
void operator delete[](void* p) noexcept { freePlain(p); }
void operator delete(void* p, size_t) noexcept { freePlain(p); }
void operator delete[](void* p, size_t) noexcept { freePlain(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { freePlain(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { freePlain(p); }
void operator delete(void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { freeAligned(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { freeAligned(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    freeAligned(p);
}

// glibc lets a program put its own malloc before the library's and still reach that
// one, so there a call from C or from inside the library is counted too.
#if defined(__GLIBC__) && !defined(TEST_UNDER_SANITIZER)
#define TEST_COUNTS_MALLOC 1
extern "C" {
void* __libc_malloc(size_t bytes);
void* __libc_calloc(size_t count, size_t bytes);
void* __libc_realloc(void* memory, size_t bytes);
void* __libc_memalign(size_t alignment, size_t bytes);
void __libc_free(void* memory);

void* malloc(size_t bytes) noexcept {
    countHeap();
    return __libc_malloc(bytes);
}
void* calloc(size_t count, size_t bytes) noexcept {
    countHeap();
    return __libc_calloc(count, bytes);
}
void* realloc(void* memory, size_t bytes) noexcept {
    countHeap();
    return __libc_realloc(memory, bytes);
}
void* memalign(size_t alignment, size_t bytes) noexcept {
    countHeap();
    return __libc_memalign(alignment, bytes);
}
void* aligned_alloc(size_t alignment, size_t bytes) noexcept {
    countHeap();
    return __libc_memalign(alignment, bytes);
}
int posix_memalign(void** out, size_t alignment, size_t bytes) noexcept {
    countHeap();
    void* const memory = __libc_memalign(alignment, bytes);
    if (memory == nullptr) return ENOMEM;
    *out = memory;
    return 0;
}
void free(void* memory) noexcept {
    if (memory != nullptr) countHeap();
    __libc_free(memory);
}
}
#endif

namespace {

using namespace satellite::screen;
using namespace satellite::screen::test;

uint64_t countedWhile(LaneThread as, void (*what)()) {
    const uint64_t before = heapCalls;
    laneThread = as;
    counting = true;
    what();
    counting = false;
    laneThread = LaneThread::None;
    return heapCalls - before;
}

struct alignas(64) Wide {
    std::array<uint8_t, 128> bytes{};
};

void testTheCount() {
    TEST("the count sees every form of new and delete, and only on the lane's threads");
    const auto plainForms = [] {
        auto* volatile one = new int(1); // volatile, or the pair may be left out
        delete one;
        auto* volatile many = new int[3]{};
        delete[] many;
        auto* volatile quiet = new (std::nothrow) int(1);
        delete quiet;
    };
    const auto wideForms = [] {
        auto* volatile one = new Wide;
        delete one;
        auto* volatile many = new Wide[2];
        delete[] many;
        auto* volatile quiet = new (std::nothrow) Wide;
        delete quiet;
    };
    EXPECT(countedWhile(LaneThread::Sender, plainForms) >= 6);
    EXPECT(countedWhile(LaneThread::Receiver, wideForms) >= 6);
    EXPECT_EQ(countedWhile(LaneThread::None, plainForms), uint64_t{0});
#ifdef TEST_COUNTS_MALLOC
    const auto c = [] {
        void* volatile memory = std::malloc(10);
        memory = std::realloc(memory, 5'000);
        std::free(memory);
        memory = std::calloc(3, 7);
        std::free(memory);
    };
    EXPECT_EQ(countedWhile(LaneThread::Sender, c), uint64_t{5});
#endif
    KeptLog log;
    laneThread = LaneThread::Sender;
    log.logMsg(LogLevel::INFO, "screen", "a line");
    laneThread = LaneThread::None;
    EXPECT_EQ(log.fromTheLane.load(), 1U);
}

void testFullFlow() {
    TEST("two streams in full flow, with loss, repairs, reports and sound: nothing is allocated");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice tv(host, "tv");
    ScreenDevice phone(host, "phone");
    EXPECT(tv.play() == ScreenAnswer::Ok && tv.sees(30));
    EXPECT(phone.ask(phone.request(PictureTarget::Other, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(phone.hears());
    tv.relay->loseDownPercent = 3;
    const uint32_t frames = tv.viewer->frames;
    const uint32_t sounds = phone.viewer->sounds;
    const uint32_t pongs = phone.viewer->pongs;
    const uint32_t shards = tv.viewer->repairShards;
    host.socket.sends = 0;
    host.socket.receives = 0;
    heapCalls = 0;
    host.log.fromTheLane = 0;
    counting = true;
    EXPECT(waitUntil([&] {
        return tv.viewer->frames >= frames + 240 && phone.viewer->sounds >= sounds + 200 &&
               phone.viewer->pongs >= pongs + 2;
    }));
    // Gaps no parity covers. The host answers one with a repair when that can arrive
    // within a frame, which a busy machine may never allow, or with another frame.
    for (uint32_t lost = 4; lost < 40 && tv.viewer->repairShards == shards; lost += 4) {
        tv.relay->loseLargeDownOnce = lost;
        EXPECT(waitUntil([&] { return tv.relay->loseLargeDownOnce == 0; }));
        const uint32_t resumed = tv.viewer->newestFrame;
        EXPECT(waitUntil([&] { return tv.viewer->newestFrame >= resumed + 10; }));
    }
    counting = false;
    EXPECT_TELLING(heapCalls == 0, heapCalls << " calls in " << host.socket.sends << " sends and "
                                             << host.socket.receives << " receives");
    EXPECT_EQ(host.log.fromTheLane.load(), 0U);
    std::cout << "  " << tv.viewer->repairShards - shards << " repair shards among them\n";
    // The threads that were counted are the ones that did the work.
    EXPECT(host.socket.sends > 240 && host.socket.receives > 100);
    EXPECT_EQ(tv.viewer->wrongFrames.load(), 0U);
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_hot_threads", [] {
        testTheCount();
        testFullFlow();
    });
}
