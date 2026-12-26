// SPDX-License-Identifier: LGPL-3.0-or-later
// The two threads of the media lane allocate nothing, free nothing and log nothing
// while a stream is in full flow: counted, on those threads, under the whole of the
// screen's host with real sockets, loss, repairs and sound.
#include "app/cast_media_bridge.h"
#include "cast_loopback.h"
#include "cast_webrtc_peer.h"
#include "core/audio/audio_jitter.h"
#include "core/audio/audio_resampler.h"
#include "screen_host_fixture.h"

#include <cstdlib>
#include <new>

#ifdef __linux__
#include <dlfcn.h>
#endif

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

// glibc lets a program put its own malloc before the library's, so there a call from C
// or from inside the library is counted too. The library's own are the next ones the
// linker would have taken.
#if defined(__GLIBC__) && !defined(TEST_UNDER_SANITIZER)
#define TEST_COUNTS_MALLOC 1
namespace {

struct LibraryHeap {
    void* (*malloc)(size_t);
    void* (*calloc)(size_t, size_t);
    void* (*realloc)(void*, size_t);
    void* (*memalign)(size_t, size_t);
    void (*free)(void*);
};

// Looking the library's functions up may itself allocate, before there is anything to
// allocate with. That comes from here and is never given back. It is all zeros, as
// calloc promises. The first call of a program comes before it has a second thread.
alignas(std::max_align_t) std::array<std::byte, 16'384> lookupBytes{};
size_t lookupUsed = 0;
bool lookingUp = false;

void* takeLookupBytes(size_t bytes) noexcept {
    const size_t step = alignof(std::max_align_t);
    if (bytes > lookupBytes.size() - lookupUsed - step) return nullptr;
    void* const memory = lookupBytes.data() + lookupUsed;
    lookupUsed += (bytes + step - 1) / step * step;
    return memory;
}

bool isLookupMemory(const void* memory) noexcept {
    const std::less<const void*> before;
    return !before(memory, lookupBytes.data()) &&
           before(memory, lookupBytes.data() + lookupBytes.size());
}

template <typename Function> void findNext(Function& out, const char* name) noexcept {
    out = reinterpret_cast<Function>(dlsym(RTLD_NEXT, name));
    if (out == nullptr) std::abort();
}

const LibraryHeap& library() noexcept {
    static constinit LibraryHeap heap{};
    static constinit bool found = false;
    if (!found) {
        lookingUp = true;
        findNext(heap.malloc, "malloc");
        findNext(heap.calloc, "calloc");
        findNext(heap.realloc, "realloc");
        findNext(heap.memalign, "memalign");
        findNext(heap.free, "free");
        lookingUp = false;
        found = true;
    }
    return heap;
}

} // namespace

extern "C" {
void* malloc(size_t size) noexcept {
    countHeap();
    return lookingUp ? takeLookupBytes(size) : library().malloc(size);
}
void* calloc(size_t nmemb, size_t size) noexcept {
    countHeap();
    return lookingUp ? takeLookupBytes(nmemb * size) : library().calloc(nmemb, size);
}
void* realloc(void* ptr, size_t size) noexcept {
    countHeap();
    if (!isLookupMemory(ptr)) return library().realloc(ptr, size);
    void* const moved = library().malloc(size);
    if (moved == nullptr) return nullptr;
    const auto* const from = static_cast<const std::byte*>(ptr);
    const auto left = static_cast<size_t>(lookupBytes.data() + lookupBytes.size() - from);
    std::copy_n(from, std::min(size, left), static_cast<std::byte*>(moved));
    return moved;
}
void* memalign(size_t alignment, size_t size) noexcept {
    countHeap();
    return library().memalign(alignment, size);
}
void* aligned_alloc(size_t alignment, size_t size) noexcept {
    countHeap();
    return library().memalign(alignment, size);
}
int posix_memalign(void** memptr, size_t alignment, size_t size) noexcept {
    countHeap();
    void* const memory = library().memalign(alignment, size);
    if (memory == nullptr) return ENOMEM;
    *memptr = memory;
    return 0;
}
void free(void* ptr) noexcept {
    if (ptr != nullptr) countHeap();
    if (!isLookupMemory(ptr)) library().free(ptr);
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
        void* volatile larger = std::realloc(memory, 5'000);
        std::free(larger != nullptr ? larger : memory);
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
    EXPECT(phone.ask(phone.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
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

void testCastWebRtcFlow() {
    TEST("live Cast WebRTC flow (SRTP H.264 + Opus + RTCP TWCC/NACK/PLI): zero heap calls on "
         "hot threads");
    using namespace satellite::cast;
    using namespace satellite::cast::test;
    const Keys keys;
    const uint16_t mdnsPort = quietPort();
    const auto bridge = std::make_shared<CastMediaBridge>();
    CastControl control(loopbackSetup(Proof(keys).anchors(), mdnsPort, bridge));
    ScreenHostFixture host({}, {}, &control, bridge);
    host.screen.start();

    CastWebRtcPeer peer;
    Habits habits;
    habits.offerSdp = peer.offerSdp();
    habits.onAnswer = [&peer](const std::string& sdp) { peer.onAnswer(sdp); };
    FakeTv tv(keys, mdnsPort, habits);

    ScreenDevice controller(host, "hot-cast");
    std::vector<CastDevice> found;
    EXPECT(waitUntil([&] {
        found = host.screen.castTargets(0).found;
        return !found.empty();
    }));
    if (found.empty()) return;
    EXPECT(controller.ask(controller.elsewhere(PictureTarget::Cast, SoundTarget::Picture,
                                               found[0].target)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] {
        return peer.dtlsEstablished.load() && peer.videoFrames.load() >= 15 &&
               peer.audioPackets.load() >= 10;
    }));

    const uint32_t framesBefore = peer.videoFrames.load();
    const uint32_t audioBefore = peer.audioPackets.load();
    host.socket.sends = 0;
    host.socket.receives = 0;
    heapCalls = 0;
    host.log.fromTheLane = 0;
    counting = true;

    peer.triggerDropAndNack(false);
    peer.triggerPli();
    EXPECT(waitUntil([&] {
        return peer.videoFrames.load() >= framesBefore + 60 &&
               peer.audioPackets.load() >= audioBefore + 30 && peer.nackRepaired.load() >= 1;
    }));

    counting = false;
    EXPECT_TELLING(heapCalls == 0, heapCalls << " calls during Cast WebRTC in " << host.socket.sends
                                             << " sends and " << host.socket.receives
                                             << " receives");
    EXPECT_EQ(host.log.fromTheLane.load(), 0U);
    EXPECT_EQ(peer.unprotectFailures.load(), 0U);
    EXPECT(host.socket.sends > 60 && host.socket.receives > 10);
    host.screen.stopShowing();
    peer.stop();
}

void testAudioJitterAndResamplerZeroAlloc() {
    TEST("AudioJitterWindow out-of-order reordering and RationalResampler steady-state chunking "
         "allocate zero heap bytes");
    AudioJitterWindow jitter;
    std::array<uint8_t, 128> pkt{};
    pkt.fill(0x5A);

    satellite::audio::RationalResampler up32to48;
    up32to48.configure(32000, 48000, 2);
    satellite::audio::RationalResampler down48to16;
    down48to16.configure(48000, 16000, 1);

    std::vector<int16_t> in32(size_t{640} * 2U, 1200);
    std::vector<int16_t> in48(960, -900);
    std::vector<int16_t> outStereo;
    outStereo.reserve(4096);
    std::vector<int16_t> outMono;
    outMono.reserve(2048);

    heapCalls = 0;
    laneThread = LaneThread::Sender;
    counting = true;
    // Exercise in-order, out-of-order, gap concealment, and late packets
    for (uint16_t base = 0; base < 200; base = static_cast<uint16_t>(base + 4)) {
        (void)jitter.push(static_cast<uint16_t>(base + 1), pkt.data(), pkt.size());
        (void)jitter.push(base, pkt.data(), pkt.size());
        (void)jitter.push(static_cast<uint16_t>(base + 3), pkt.data(), pkt.size()); // gap at base+2
        (void)jitter.push(static_cast<uint16_t>(base + 2), pkt.data(), pkt.size()); // late or fills
    }
    for (int i = 0; i < 100; ++i) {
        outStereo.clear();
        up32to48.process(in32.data(), 640, outStereo);
        outMono.clear();
        down48to16.process(in48.data(), 960, outMono);
    }
    counting = false;
    laneThread = LaneThread::None;
    EXPECT_TELLING(heapCalls == 0,
                   heapCalls << " heap calls in AudioJitterWindow/RationalResampler");
    EXPECT(!outStereo.empty() && !outMono.empty());
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_hot_threads", [] {
        testTheCount();
        testAudioJitterAndResamplerZeroAlloc();
        testFullFlow();
        testCastWebRtcFlow();
    });
}
