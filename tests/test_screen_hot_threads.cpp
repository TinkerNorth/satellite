// SPDX-License-Identifier: LGPL-3.0-or-later
// The two threads of the media lane allocate nothing, free nothing and log nothing
// while a stream is in full flow: counted, on those threads, under the whole of the
// screen's host with real sockets, loss, repairs and sound.
#include "app/cast_media_bridge.h"
#include "cast_loopback.h"
#include "cast_webrtc_peer.h"
#include "core/audio/audio_jitter.h"
#include "core/audio/audio_resampler.h"
#include "core/screen/bitstream_vui.h"
#include "core/screen/cursor_shape_ring.h"
#include "screen_host_fixture.h"

#ifdef _WIN32
#include "platform/windows/screen/win_bitstream.h"
#elif defined(__linux__)
#include "platform/linux/screen/linux_bitstream.h"
#endif

#include <cmath>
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

void testBitstreamSanitizersZeroAlloc() {
    TEST("bitstream sanitizers (H.264/HEVC SDR + HDR10 SEI) allocate zero heap bytes");
    // Build a syntactically valid H.264 SPS (no VUI) and HEVC Main10 SPS (reorder=2)
    // before enabling heap counting so the hot-path patcher actually parses and
    // rewrites every SPS + injects HDR10 SEI with zero allocations.
    struct BitPack {
        std::vector<bool> bits;
        void u(uint32_t count, uint64_t val) {
            for (uint32_t i = count; i > 0U; --i) {
                bits.push_back(((val >> (i - 1U)) & 1ULL) != 0ULL);
            }
        }
        void ue(uint32_t val) {
            const uint64_t coded = uint64_t{val} + 1ULL;
            uint32_t len = 0U;
            while ((coded >> (len + 1U)) != 0ULL) ++len;
            u(len, 0U);
            u(len + 1U, coded);
        }
        std::vector<uint8_t> rbsp() const {
            std::vector<bool> all = bits;
            all.push_back(true);
            while (all.size() % 8U != 0U) all.push_back(false);
            std::vector<uint8_t> bytes(all.size() / 8U, 0U);
            for (size_t i = 0U; i < all.size(); ++i) {
                if (all[i]) {
                    bytes[i / 8U] = static_cast<uint8_t>(bytes[i / 8U] | (1U << (7U - (i % 8U))));
                }
            }
            return bytes;
        }
    };

    BitPack h264SpsBits;
    h264SpsBits.u(8, 100); // High profile
    h264SpsBits.u(8, 0);
    h264SpsBits.u(8, 41);
    h264SpsBits.ue(0); // sps_id
    h264SpsBits.ue(1); // chroma 4:2:0
    h264SpsBits.ue(0); // bit_depth_luma_minus8
    h264SpsBits.ue(0); // bit_depth_chroma_minus8
    h264SpsBits.u(1, 0);
    h264SpsBits.u(1, 0);
    h264SpsBits.ue(4); // log2_max_frame_num_minus4
    h264SpsBits.ue(0); // poc_type = 0
    h264SpsBits.ue(4); // log2_max_poc_lsb_minus4
    h264SpsBits.ue(2); // max_num_ref_frames
    h264SpsBits.u(1, 0);
    h264SpsBits.ue(119); // 1920
    h264SpsBits.ue(67);  // 1088
    h264SpsBits.u(1, 1); // frame_mbs_only
    h264SpsBits.u(1, 1); // direct_8x8
    h264SpsBits.u(1, 0); // crop
    h264SpsBits.u(1, 0); // vui_present = 0
    const std::vector<uint8_t> h264Esc = rbspToNal(h264SpsBits.rbsp());
    std::vector<uint8_t> h264Au = {0x00, 0x00, 0x00, 0x01, 0x67};
    h264Au.insert(h264Au.end(), h264Esc.begin(), h264Esc.end());
    const std::array<uint8_t, 20> h264Tail = {
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80, 0x00, 0x00,
        0x00, 0x01, 0x0C, 0xFF, 0xFF, 0x80, 0x00, 0x00, 0x00, 0x01,
    };
    h264Au.insert(h264Au.end(), h264Tail.begin(), h264Tail.end());
    h264Au.push_back(0x65);

    BitPack hevcSpsBits;
    hevcSpsBits.u(4, 0); // vps_id
    hevcSpsBits.u(3, 0); // max_sub_layers_minus1
    hevcSpsBits.u(1, 1); // temporal_id_nesting
    hevcSpsBits.u(8, 2); // Main10 profile
    hevcSpsBits.u(32, 0x20000000U);
    hevcSpsBits.u(48, 0x900000000000ULL);
    hevcSpsBits.u(8, 120);
    hevcSpsBits.ue(0); // sps_id
    hevcSpsBits.ue(1); // chroma 4:2:0
    hevcSpsBits.ue(1920);
    hevcSpsBits.ue(1088);
    hevcSpsBits.u(1, 0); // crop
    hevcSpsBits.ue(2);   // 10-bit luma
    hevcSpsBits.ue(2);   // 10-bit chroma
    hevcSpsBits.ue(4);   // log2_max_poc_lsb_minus4
    hevcSpsBits.u(1, 0); // sub_layer_ordering
    hevcSpsBits.ue(4);   // max_dec_pic_buffering_minus1
    hevcSpsBits.ue(2);   // max_num_reorder_pics = 2 (must be patched to 0)
    hevcSpsBits.ue(2);   // max_latency_increase_plus1
    hevcSpsBits.ue(0);   // log2_min_luma_cb_size_minus3
    hevcSpsBits.ue(3);
    hevcSpsBits.ue(0);
    hevcSpsBits.ue(3);
    hevcSpsBits.ue(0);
    hevcSpsBits.ue(0);
    hevcSpsBits.u(1, 0); // scaling_list
    hevcSpsBits.u(1, 0); // amp
    hevcSpsBits.u(1, 0); // sao
    hevcSpsBits.u(1, 0); // pcm
    hevcSpsBits.ue(0);   // num_short_term_ref_pic_sets
    hevcSpsBits.u(1, 0); // long_term_ref_pics
    hevcSpsBits.u(1, 0); // temporal_mvp
    hevcSpsBits.u(1, 0); // strong_intra_smoothing
    hevcSpsBits.u(1, 0); // vui_parameters_present_flag = 0 (will be rewritten to HDR10)
    hevcSpsBits.u(1, 0); // sps_extension_present_flag
    const std::vector<uint8_t> hevcEsc = rbspToNal(hevcSpsBits.rbsp());
    std::vector<uint8_t> hevcAu = {0x00, 0x00, 0x00, 0x01, 0x42, 0x01};
    hevcAu.insert(hevcAu.end(), hevcEsc.begin(), hevcEsc.end());
    const std::array<uint8_t, 17> hevcTail = {
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x73, 0xD1,
        0x89, 0x00, 0x00, 0x00, 0x01, 0x4C, 0x01, 0x80,
    };
    hevcAu.insert(hevcAu.end(), hevcTail.begin(), hevcTail.end());

    std::vector<uint8_t> outH264;
    outH264.reserve(4096);
    std::vector<uint8_t> outHevc;
    outHevc.reserve(4096);

    NormalizeOptions h264Opts{};
    h264Opts.codec = VideoCodec::H264;
    h264Opts.inputFormat = BitstreamFormat::AnnexB;
    h264Opts.stripAudAndFiller = true;
    h264Opts.patchSps = true;

    NormalizeOptions hevcHdrOpts{};
    hevcHdrOpts.codec = VideoCodec::Hevc;
    hevcHdrOpts.inputFormat = BitstreamFormat::AnnexB;
    hevcHdrOpts.stripAudAndFiller = true;
    hevcHdrOpts.patchSps = true;
    hevcHdrOpts.colorProfile = ColorProfile::Hdr10PqBt2020Limited;
    hevcHdrOpts.hdr10Metadata = Hdr10MasteringMetadata{};

    heapCalls = 0;
    laneThread = LaneThread::Sender;
    counting = true;
    for (int i = 0; i < 64; ++i) {
        (void)normalizeAccessUnit(h264Au, h264Opts, outH264);
        (void)normalizeAccessUnit(hevcAu, hevcHdrOpts, outHevc);
#ifdef _WIN32
        (void)sanitizeWindowsAnnexB(VideoCodec::H264, h264Au, outH264);
        (void)sanitizeWindowsAnnexB(VideoCodec::Hevc, hevcAu, outHevc,
                                    ColorProfile::Hdr10PqBt2020Limited, Hdr10MasteringMetadata{});
#elif defined(__linux__)
        (void)linuxos::sanitizeAnnexB(VideoCodec::H264, h264Au, outH264);
        (void)linuxos::sanitizeAnnexB(VideoCodec::Hevc, hevcAu, outHevc,
                                      ColorProfile::Hdr10PqBt2020Limited, Hdr10MasteringMetadata{});
#endif
    }
    counting = false;
    laneThread = LaneThread::None;
    EXPECT_TELLING(heapCalls == 0, heapCalls << " heap calls in bitstream sanitizers");
    EXPECT(!outH264.empty() && !outHevc.empty());
    // Confirm the SPS was genuinely rewritten (VUI present, zero reorder, HDR10 PQ BT.2020).
    H264ParameterSets h264Params;
    EXPECT(extractH264SpsPps(outH264, h264Params));
    H264SpsInfo h264Info{};
    EXPECT(inspectH264Sps(h264Params.sps, h264Info));
    EXPECT(h264Info.vuiPresent && h264Info.maxNumReorderFrames == 0U &&
           h264Info.colourPrimaries == VUI_COLOUR_BT709);

    HevcSpsInfo hevcInfo{};
    const auto hevcSlices = splitAnnexBNals(outHevc);
    bool sawPatchedHevcSps = false;
    bool sawHdr10Sei = false;
    for (const NalSlice& sl : hevcSlices) {
        const auto nal =
            std::span<const uint8_t>(outHevc).subspan(sl.payloadOffset, sl.payloadSize);
        if (nal.size() >= 2U) {
            const uint32_t nalType = (satellite::bits::u32(nal[0]) >> 1U) & 0x3FU;
            if (nalType == HEVC_NAL_SPS && inspectHevcSps(nal, hevcInfo)) {
                sawPatchedHevcSps = hevcInfo.allLayersZeroReorder &&
                                    hevcInfo.colourPrimaries == VUI_COLOUR_BT2020_PRIMARIES &&
                                    hevcInfo.transferCharacteristics == VUI_TRANSFER_PQ_ST2084;
            } else if (nalType == HEVC_NAL_PREFIX_SEI) {
                sawHdr10Sei = true;
            }
        }
    }
    EXPECT(sawPatchedHevcSps && sawHdr10Sei);
}

void testRumbleHotStateReduceHapticZeroAlloc() {
    TEST("RumbleHotState / SessionService::reduceHapticWindow allocates zero heap bytes");
    struct NoAllocGamepad final : IGamepadPort {
        bool busOpen = false;
        bool ensureBusOpen() override {
            busOpen = true;
            return true;
        }
        bool isBusOpen() const override { return busOpen; }
        void closeBus() override { busOpen = false; }
        bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
        bool unplugDevice(uint32_t) override { return true; }
        bool isDevicePlugged(uint32_t) const override { return true; }
        bool submitReport(uint32_t, const GamepadReport&) override { return true; }
        void setRumbleCallback(RumbleCallback) override {}
    };
    struct NoAllocClient final : IClientPort {
        std::atomic<uint64_t> rumbles{0};
        void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
        void removeClientAddr(uint32_t) override {}
        void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {}
        void sendSessionClose(const Connection&, uint8_t) override {}
        void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {
            rumbles.fetch_add(1, std::memory_order_relaxed);
        }
        void sendRumbleEndpoint(const SessionEndpoint&, uint8_t, const RumbleReport&) override {
            rumbles.fetch_add(1, std::memory_order_relaxed);
        }
        void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
        void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
        void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
        void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
        void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
        void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                              size_t) override {}
        void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                             size_t) override {}
    };
    struct NullLog final : ILogPort {
        void logMsg(LogLevel, const std::string&, const std::string&) override {}
    };

    NoAllocGamepad pad;
    NoAllocClient client;
    NullLog log;
    SessionService svc(pad, client, log);
    svc.setRandomBytes([next = uint8_t{1}](uint8_t* dst, size_t n) mutable {
        for (size_t i = 0; i < n; ++i) dst[i] = ++next;
    });
    CryptoKey pairingKey{};
    pairingKey.fill(0x2A);
    ControllerDescriptor desc;
    desc.ctrlIdx = 0;
    desc.type = CONTROLLER_TYPE_XBOX;
    desc.caps = CAP_RUMBLE;
    const SessionUpsertResult res = svc.upsertSession("hot-rumble-dev", "Hot", "127.0.0.1",
                                                      pairingKey, {desc}, false, 5, false);
    EXPECT(res.ok);
    const auto snap = svc.getConnectionsSnapshot();
    EXPECT(!snap.connections.empty() && !snap.connections[0].controllers.empty());
    const uint32_t serial = snap.connections[0].controllers[0].serial;

    constexpr size_t HAPTIC_SAMPLES =
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * static_cast<size_t>(AUDIO_HAPTIC_CHANNELS);
    std::array<int16_t, HAPTIC_SAMPLES> loud{};
    std::array<int16_t, HAPTIC_SAMPLES> silent{};
    for (int i = 0; i < AUDIO_FRAME_SAMPLES; ++i) {
        const double phase = 2.0 * 3.141592653589793 * 120.0 * static_cast<double>(i) / 48000.0;
        const auto sample = static_cast<int16_t>(24000.0 * std::sin(phase));
        loud[static_cast<size_t>(i) * 2U] = sample;
        loud[static_cast<size_t>(i) * 2U + 1U] = sample;
    }

    heapCalls = 0;
    laneThread = LaneThread::Sender;
    counting = true;
    for (uint32_t i = 0U; i < 64U; ++i) {
        const int16_t* pcm = ((i & 1U) == 0U) ? loud.data() : silent.data();
        (void)svc.handleHapticAudioFromBackend(serial, pcm, AUDIO_FRAME_SAMPLES);
    }
    counting = false;
    laneThread = LaneThread::None;
    EXPECT_TELLING(heapCalls == 0, heapCalls << " heap calls in reduceHapticWindow/RumbleHotState");
    EXPECT(client.rumbles.load(std::memory_order_relaxed) >= 64U);
}

void testCursorShapeRingMultiReaderZeroAlloc() {
    TEST("B-9: CursorShapeRing 4-reader + 1-writer performs 0 heap allocs/frees on hot threads");
    using namespace satellite::screen;
    auto ring = std::make_unique<CursorShapeRing>();
    std::array<std::unique_ptr<CursorShapeCopy>, 4> readerBufs;
    for (auto& b : readerBufs) { b = std::make_unique<CursorShapeCopy>(); }

    constexpr uint64_t WRITES = 2000ULL;
    std::atomic<bool> startFlag{false};
    std::atomic<bool> writerDone{false};
    std::atomic<uint64_t> corrupt{0ULL};
    std::atomic<uint64_t> reads{0ULL};

    std::vector<std::thread> readers;
    readers.reserve(readerBufs.size());
    for (auto& readerBuf : readerBufs) {
        CursorShapeCopy* const localPtr = readerBuf.get();
        readers.emplace_back([&, localPtr]() {
            while (!startFlag.load(std::memory_order_acquire)) { std::this_thread::yield(); }
            laneThread = LaneThread::Sender;
            CursorShapeCopy& local = *localPtr;
            uint64_t lastGen = 0ULL;
            while (!writerDone.load(std::memory_order_acquire) ||
                   lastGen < ring->latestGeneration()) {
                if (ring->copyIfNewer(lastGen, local)) {
                    const auto fill = static_cast<uint8_t>(local.generation & 0xFFU);
                    bool bad = (local.generation != lastGen) || (local.byteSize != 256U);
                    for (uint32_t i = 0U; !bad && i < local.byteSize; ++i) {
                        if (local.bytes[i] != fill) { bad = true; }
                    }
                    if (bad) { corrupt.fetch_add(1ULL, std::memory_order_relaxed); }
                    reads.fetch_add(1ULL, std::memory_order_relaxed);
                } else {
                    std::this_thread::yield();
                }
            }
            laneThread = LaneThread::None;
        });
    }

    heapCalls = 0;
    counting = true;
    startFlag.store(true, std::memory_order_release);
    laneThread = LaneThread::Sender;
    std::array<uint8_t, 256> payload{};
    for (uint64_t g = 1ULL; g <= WRITES; ++g) {
        payload.fill(static_cast<uint8_t>(g & 0xFFU));
        EXPECT(ring->publish(1U, 8U, 8U, 32U, payload));
    }
    laneThread = LaneThread::None;
    writerDone.store(true, std::memory_order_release);
    for (std::thread& t : readers) { t.join(); }
    counting = false;

    EXPECT_TELLING(heapCalls == 0, heapCalls << " heap calls in CursorShapeRing publish/copy");
    EXPECT_EQ(corrupt.load(), 0ULL);
    EXPECT(reads.load() >= readerBufs.size());
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_hot_threads", [] {
        testTheCount();
        testAudioJitterAndResamplerZeroAlloc();
        testBitstreamSanitizersZeroAlloc();
        testRumbleHotStateReduceHapticZeroAlloc();
        testCursorShapeRingMultiReaderZeroAlloc();
        testFullFlow();
        testCastWebRtcFlow();
    });
}
