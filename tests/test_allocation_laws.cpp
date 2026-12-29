// SPDX-License-Identifier: LGPL-3.0-or-later
// Mechanical steady-state zero-allocation law test across Satellite's 7 hot subsystems:
//   1. HotInputDispatcher (ThreadRole::Receive)
//   2. PointerWorker (ThreadRole::Pointer)
//   3. MicWorker (ThreadRole::Mic, real libopus decode)
//   4. OutboundAudioRouter (ThreadRole::AudioWorker, real libopus speaker + haptic + rumble)
//   5. ScreenSender + CastRtpSender (ThreadRole::ScreenSend, native FEC+audio+cursor + Cast SRTP)
//   6. ScreenReceiver (ThreadRole::ScreenReceive, native PING/REPORT + Cast STUN/SRTCP demux)
//   7. FanoutPictureSink, PipelineOrderWakeHub, CursorLaneFanout, ExternalPictureSink,
//      ExternalSoundSink (ThreadRole::ScreenPicture / AudioWorker)
//
// Per ERR-R4-05, global operator new/delete interception is disabled whenever built
// under ASan/TSan, and CMake also excludes this target on sanitizer presets.

#include "adapters/audio/opus_codec.h"
#include "adapters/screen/encode_pipeline_pool.h"
#include "app/screen_worker_context.h"
#include "core/bits.h"
#include "core/cast/rtcp_wire.h"
#include "core/cast/sha1_hmac.h"
#include "core/cast/stun_wire.h"
#include "core/hot_table.h"
#include "core/mic_worker.h"
#include "core/pointer_worker.h"
#include "core/screen/gf_kernel.h"
#include "core/screen/media_wire.h"
#include "core/session/backend_feedback_router.h"
#include "core/session/hot_input_dispatcher.h"
#include "core/session/outbound_audio_router.h"
#include "core/spsc_ring.h"
#include "core/sys/timed_wake.h"
#include "net/media_crypto.h"
#include "net/screen_lanes.h"
#include "net/srtp_session.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#if defined(__has_feature)
#define SATELLITE_HAS_ASAN __has_feature(address_sanitizer)
#define SATELLITE_HAS_TSAN __has_feature(thread_sanitizer)
#else
#define SATELLITE_HAS_ASAN 0
#define SATELLITE_HAS_TSAN 0
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || SATELLITE_HAS_ASAN ||         \
    SATELLITE_HAS_TSAN
#define SATELLITE_ALLOC_TEST_UNDER_SANITIZER 1
#else
#define SATELLITE_ALLOC_TEST_UNDER_SANITIZER 0
#endif

#if SATELLITE_ALLOC_TEST_UNDER_SANITIZER

int main() {
    std::cout << "test_allocation_laws: skipped under sanitizer (ERR-R4-05)\n";
    return EXIT_SUCCESS;
}

#else

namespace {

thread_local int gTlsScopeDepth = 0;
thread_local uint64_t gTlsAllocs = 0;

std::atomic<int> gGlobalScopeDepth{0};
std::atomic<uint64_t> gGlobalAllocs{0};

void noteAlloc() noexcept {
    if (gTlsScopeDepth > 0) { ++gTlsAllocs; }
    if (gGlobalScopeDepth.load(std::memory_order_relaxed) > 0) {
        gGlobalAllocs.fetch_add(1U, std::memory_order_relaxed);
    }
}

void* allocPlain(size_t bytes) noexcept {
    noteAlloc();
    return std::malloc(bytes == 0U ? 1U : bytes);
}

void* allocAligned(size_t bytes, std::align_val_t alignment) noexcept {
    noteAlloc();
    const auto align = static_cast<size_t>(alignment);
    const size_t sz = bytes == 0U ? 1U : bytes;
#ifdef _WIN32
    return _aligned_malloc(sz, align);
#else
    void* out = nullptr;
    return posix_memalign(&out, std::max(align, sizeof(void*)), sz) == 0 ? out : nullptr;
#endif
}

void* orThrow(void* p) {
    if (p == nullptr) { throw std::bad_alloc(); }
    return p;
}

void (*volatile const kFreeFn)(void*) = std::free;

void freePlain(void* p) noexcept {
    if (p != nullptr) { noteAlloc(); }
    kFreeFn(p);
}

void freeAligned(void* p) noexcept {
    if (p != nullptr) { noteAlloc(); }
#ifdef _WIN32
    _aligned_free(p);
#else
    kFreeFn(p);
#endif
}

class ZeroAllocScope {
  public:
    ZeroAllocScope() noexcept : startAllocs_(gTlsAllocs) { ++gTlsScopeDepth; }
    ~ZeroAllocScope() noexcept { --gTlsScopeDepth; }
    ZeroAllocScope(const ZeroAllocScope&) = delete;
    ZeroAllocScope& operator=(const ZeroAllocScope&) = delete;

    uint64_t elapsed() const noexcept { return gTlsAllocs - startAllocs_; }

  private:
    uint64_t startAllocs_ = 0U;
};

class GlobalZeroAllocScope {
  public:
    GlobalZeroAllocScope() noexcept {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        startAllocs_ = gGlobalAllocs.load(std::memory_order_seq_cst);
        gGlobalScopeDepth.fetch_add(1, std::memory_order_seq_cst);
    }
    ~GlobalZeroAllocScope() noexcept { gGlobalScopeDepth.fetch_sub(1, std::memory_order_seq_cst); }
    GlobalZeroAllocScope(const GlobalZeroAllocScope&) = delete;
    GlobalZeroAllocScope& operator=(const GlobalZeroAllocScope&) = delete;

    uint64_t elapsed() const noexcept {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return gGlobalAllocs.load(std::memory_order_seq_cst) - startAllocs_;
    }

  private:
    uint64_t startAllocs_ = 0U;
};

} // namespace

void* operator new(size_t sz) { return orThrow(allocPlain(sz)); }
void* operator new[](size_t sz) { return orThrow(allocPlain(sz)); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return allocPlain(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return allocPlain(sz); }
void* operator new(size_t sz, std::align_val_t a) { return orThrow(allocAligned(sz, a)); }
void* operator new[](size_t sz, std::align_val_t a) { return orThrow(allocAligned(sz, a)); }
void* operator new(size_t sz, std::align_val_t a, const std::nothrow_t&) noexcept {
    return allocAligned(sz, a);
}
void* operator new[](size_t sz, std::align_val_t a, const std::nothrow_t&) noexcept {
    return allocAligned(sz, a);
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

namespace {

namespace sess = satellite::session;
namespace scr = satellite::screen;
namespace cast = satellite::cast;

int gFailures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

class NullLog final : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string&) override {}
};

class ZeroAllocGamepad final : public IGamepadPort {
  public:
    std::atomic<uint64_t> inputs{0};
    std::atomic<uint64_t> motions{0};
    std::atomic<uint64_t> batteries{0};
    std::atomic<uint64_t> touchpads{0};
    std::atomic<uint64_t> mice{0};
    std::atomic<uint64_t> absMice{0};
    std::atomic<uint64_t> keys{0};
    std::atomic<uint64_t> touches{0};
    std::atomic<uint64_t> pens{0};
    std::atomic<uint64_t> micSamples{0};

    bool ensureBusOpen() override { return true; }
    void closeBus() override {}
    bool isBusOpen() const override { return true; }
    bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
    bool unplugDevice(uint32_t) override { return true; }
    bool submitReport(uint32_t, const GamepadReport&) override {
        inputs.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool submitMotion(uint32_t, const MotionReport&) override {
        motions.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool submitBattery(uint32_t, const BatteryReport&) override {
        batteries.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool submitTouchpad(uint32_t, const TouchpadReport&) override {
        touchpads.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    void setRumbleCallback(RumbleCallback) override {}
    bool supportsRelativeMouse() const override { return true; }
    bool submitRelativeMouse(int, int, const MouseButtons&, int) override {
        mice.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool supportsAbsolutePointer() const override { return true; }
    bool submitAbsolutePointer(uint16_t, uint16_t, const MouseButtons&, uint8_t, int,
                               int) override {
        absMice.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool supportsKeyboard() const override { return true; }
    bool submitKeyboard(uint16_t, uint16_t, uint8_t) override {
        keys.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool supportsTouchPen() const override { return true; }
    bool submitTouch(const TouchReport&) override {
        touches.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool submitPen(const PenReport&) override {
        pens.fetch_add(1U, std::memory_order_relaxed);
        return true;
    }
    bool submitMicAudioPcm(uint32_t, const int16_t*, size_t samples) override {
        micSamples.fetch_add(samples, std::memory_order_relaxed);
        return true;
    }
};

class ZeroAllocClient final : public IClientPort {
  public:
    std::atomic<uint64_t> heartbeats{0};
    std::atomic<uint64_t> rumbles{0};
    std::atomic<uint64_t> speakers{0};
    std::atomic<uint64_t> haptics{0};

    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {
        heartbeats.fetch_add(1U, std::memory_order_relaxed);
    }
    void sendSessionClose(const Connection&, uint8_t) override {}
    void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {
        rumbles.fetch_add(1U, std::memory_order_relaxed);
    }
    void sendRumbleEndpoint(const SessionEndpoint&, uint8_t, const RumbleReport&) override {
        rumbles.fetch_add(1U, std::memory_order_relaxed);
    }
    void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
    void sendLightbarEndpoint(const SessionEndpoint&, uint8_t, uint8_t, uint8_t, uint8_t) override {
    }
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
    void sendTriggerEffectsEndpoint(const SessionEndpoint&, uint8_t,
                                    const TriggerEffectsReport&) override {}
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
    void sendPlayerLedsEndpoint(const SessionEndpoint&, uint8_t, uint8_t) override {}
    void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
    void sendMicLedEndpoint(const SessionEndpoint&, uint8_t, uint8_t) override {}
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {
        speakers.fetch_add(1U, std::memory_order_relaxed);
    }
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {
        haptics.fetch_add(1U, std::memory_order_relaxed);
    }
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
};

void bindHotPad(HotTable& hot, int slotIdx, uint32_t token, uint8_t ctrlIdx, uint32_t serial,
                uint32_t plugGen, uint16_t caps, uint8_t touchpadMode = TOUCHPAD_MODE_DS4) {
    HotSlot& slot = hot.slots[static_cast<size_t>(slotIdx)];
    slot.token.store(token, std::memory_order_relaxed);
    slot.keyEpoch.store(1U, std::memory_order_relaxed);
    slot.session.store(hotSessionWord(1U, true, true, true, true, true, true, true),
                       std::memory_order_relaxed);
    slot.clientAddr.store(packClientAddr(0x0100007FU, 55000U), std::memory_order_relaxed);
    slot.ctrl[ctrlIdx].store(hotCtrlWord(true, serial), std::memory_order_relaxed);
    slot.padInfo[ctrlIdx].store(hotPadInfo(caps, CONTROLLER_TYPE_DUALSENSE, touchpadMode),
                                std::memory_order_relaxed);
    slot.padGen[ctrlIdx].store(plugGen, std::memory_order_relaxed);
    hot.padOwners[serial].store(hotPadOwner(slotIdx, ctrlIdx), std::memory_order_release);
    hot.publish(slotIdx, token);
}

void testSelfCheck() {
    uint64_t caught = 0U;
    {
        const ZeroAllocScope scope;
        void* p = ::operator new(32U);
        ::operator delete(p);
        caught = scope.elapsed();
    }
    CHECK(caught >= 2U); // new + delete both counted
}

// ── Subsystem 1: HotInputDispatcher (ThreadRole::Receive) ────────────────────
void testHotInputDispatcherZeroAlloc() {
    HotTable hot;
    RxEpoch rx;
    ZeroAllocGamepad backend;
    ZeroAllocClient client;
    NullLog log;
    std::atomic<int> activePads{1};
    const auto now = std::chrono::steady_clock::now();
    PointerWorker pointer(backend, log, hot, &rx, &client, [] { return true; });
    MicWorker mic(backend, log, hot, rx, nullptr);
    sess::BackendFeedbackRouter feedback(hot, rx, client, now);
    sess::OutboundAudioRouter audio(hot, rx, client, mic, nullptr, feedback);
    sess::HotInputDispatcher disp(hot, rx, backend, client, log, pointer, mic, audio, activePads);

    const uint32_t token = 0x11223344U;
    const auto fullCaps = static_cast<uint16_t>(
        static_cast<unsigned>(CAP_RUMBLE) | static_cast<unsigned>(CAP_MOTION) |
        static_cast<unsigned>(CAP_SPEAKER) | static_cast<unsigned>(CAP_HAPTIC_AUDIO) |
        static_cast<unsigned>(CAP_MIC));
    bindHotPad(hot, 0, token, 0U, 1U, 1U, fullCaps, TOUCHPAD_MODE_MOUSE);

    InputReport in{};
    in.pad.wButtons = 0x0001U;
    in.pad.sThumbLX = 1200;
    MotionReport motion{};
    motion.accelX = 100;
    BatteryReport batt{};
    batt.level = 85U;
    TouchpadReport tp{};
    tp.finger0.active = true;
    tp.finger0.trackingId = 1U;
    tp.finger0.x = 500;
    tp.finger0.y = 400;
    tp.eventTimeMs = 10U;
    PointerRelReport rel{};
    rel.dx = 4;
    rel.dy = -2;
    PointerAbsReport abs{};
    abs.xNorm = 16384U;
    abs.yNorm = 16384U;
    KeyboardReport kb{};
    kb.seq = 1U;
    kb.hidUsage = 0x04U;
    kb.flags = 0x01U;
    TouchReport touch{};
    touch.contactCount = 1U;
    touch.points[0].pointerId = 1U;
    touch.points[0].eventType = 1U;
    PenReport pen{};
    pen.eventType = 1U;
    pen.toolAndBtns = 0x11U;

    // Warmup one pass
    (void)disp.handleGamepadDataAndUpdate(token, 1U, 0x0100007FU, 55000U, 0U, in, 0, now);
    pointer.drainForTest();

    uint64_t allocs = 0U;
    {
        const ZeroAllocScope scope;
        for (uint32_t i = 2U; i < 12U; ++i) {
            CryptoKey key{};
            uint32_t lastCtr = 0U;
            bool seen = false;
            int hint = -1;
            (void)disp.getDecryptInfo(token, key, lastCtr, &seen, &hint);
            disp.updatePostDecryptV4(token, i, 0x0100007FU, 55000U, hint, now);
            (void)disp.handleGamepadData(token, 0U, in);
            (void)disp.handleGamepadDataAndUpdate(token, i + 100U, 0x0100007FU, 55000U, 0U, in,
                                                  hint, now);
            (void)disp.handleMotionData(token, 0U, motion);
            (void)disp.handleBatteryUpdate(token, 0U, batt);
            tp.finger0.x = static_cast<int16_t>(500 + static_cast<int>(i) * 2);
            tp.eventTimeMs = 10U + i * 8U;
            (void)disp.handleTouchpadData(token, 0U, tp, true);
            (void)disp.handlePointerData(token, tp, true);
            kb.seq = static_cast<uint16_t>(i);
            (void)disp.handleKeyboardData(token, kb, true);
            (void)disp.handlePointerAbsData(token, abs, true);
            (void)disp.handlePointerRelData(token, rel, true);
            (void)disp.handleTouchData(token, touch, true);
            (void)disp.handlePenData(token, pen, true);
            disp.answerHeartbeat(token, nullptr, nullptr, nullptr);
        }
        allocs = scope.elapsed();
    }
    pointer.drainForTest();
    CHECK(allocs == 0U);
    CHECK(backend.inputs.load() >= 20U);
    CHECK(backend.motions.load() == 10U);
    CHECK(backend.batteries.load() == 10U);
    CHECK(client.heartbeats.load() == 10U);
}

// ── Subsystem 2: PointerWorker (ThreadRole::Pointer) ─────────────────────────
void testPointerWorkerZeroAlloc() {
    HotTable hot;
    RxEpoch rx;
    ZeroAllocGamepad backend;
    ZeroAllocClient client;
    NullLog log;
    PointerWorker pointer(backend, log, hot, &rx, &client, [] { return true; });
    bindHotPad(hot, 0, 0x22334455U, 0U, 1U, 1U, CAP_RUMBLE, TOUCHPAD_MODE_MOUSE);

    PointerFrame warm{};
    warm.kind = PointerFrame::Kind::RawRel;
    warm.slot = 0;
    warm.row = 1U;
    warm.serial = 1U;
    warm.stamp = 1U;
    warm.rawRel.dx = 1;
    CHECK(pointer.pushFrame(warm));
    CHECK(pointer.drainForTest());

    uint64_t allocs = 0U;
    {
        const GlobalZeroAllocScope scope;
        for (int i = 0; i < 8; ++i) {
            PointerFrame f{};
            f.slot = 0;
            f.row = 1U;
            f.serial = 1U;
            f.stamp = 1U;
            f.kind = PointerFrame::Kind::RawRel;
            f.rawRel.dx = 3;
            f.rawRel.dy = -2;
            (void)pointer.pushFrame(f);

            f.kind = PointerFrame::Kind::AbsPointer;
            f.abs.xNorm = 20000U;
            f.abs.yNorm = 20000U;
            (void)pointer.pushFrame(f);

            f.kind = PointerFrame::Kind::Keyboard;
            f.keyboard.seq = static_cast<uint16_t>(i + 1);
            f.keyboard.hidUsage = 0x05U;
            f.keyboard.flags = 0x01U;
            (void)pointer.pushFrame(f);

            f.kind = PointerFrame::Kind::Touch;
            f.touch.contactCount = 1U;
            f.touch.points[0].pointerId = 1U;
            f.touch.points[0].eventType = 1U;
            (void)pointer.pushFrame(f);

            f.kind = PointerFrame::Kind::Pen;
            f.pen.eventType = 1U;
            f.pen.toolAndBtns = 0x11U;
            (void)pointer.pushFrame(f);
        }
        (void)pointer.drainForTest();
        allocs = scope.elapsed();
    }
    CHECK(allocs == 0U);
    CHECK(backend.mice.load() >= 8U);
    CHECK(backend.absMice.load() >= 8U);
    CHECK(backend.keys.load() >= 8U);
    CHECK(backend.touches.load() >= 8U);
    CHECK(backend.pens.load() >= 8U);
}

// ── Subsystem 3: MicWorker (ThreadRole::Mic, real Opus decode) ───────────────
void testMicWorkerZeroAlloc() {
    HotTable hot;
    RxEpoch rx;
    ZeroAllocGamepad backend;
    NullLog log;
    satellite::audio::OpusCodecFactory codecs;

    bindHotPad(hot, 0, 0x33445566U, 0U, 1U, 1U, CAP_MIC);
    MicWorker mic(backend, log, hot, rx, &codecs);
    // Cold-stage the Opus decoder just as SessionService Topology does on plug.
    mic.stageDecoder(1U, codecs.makeMicDecoder());

    // Encode one valid 20 ms 48 kHz mono Opus frame cold.
    auto micEnc = satellite::audio::OpusStreamEncoder::create(satellite::audio::Stream::Mic);
    CHECK(micEnc != nullptr);
    std::array<int16_t, AUDIO_FRAME_SAMPLES> monoPcm{};
    for (size_t i = 0U; i < monoPcm.size(); ++i) {
        monoPcm[i] = static_cast<int16_t>(std::sin(static_cast<double>(i) * 0.12) * 8000.0);
    }
    std::array<uint8_t, MIC_PACKET_MAX_BYTES> opusPkt{};
    const size_t opusLen =
        micEnc->encode(monoPcm.data(), monoPcm.size(), opusPkt.data(), opusPkt.size());
    CHECK(opusLen > 0U);

    // Warm up Mic thread & consume staged decoder once.
    {
        MicPacket* pkt = mic.claim();
        CHECK(pkt != nullptr);
        pkt->serial = 1U;
        pkt->gen = 1U;
        pkt->slot = 0;
        pkt->ctrlIdx = 0U;
        pkt->keyEpoch = 1U;
        pkt->seq = 1U;
        pkt->length = static_cast<uint16_t>(opusLen);
        std::memcpy(pkt->bytes, opusPkt.data(), opusLen);
        mic.publish();
        CHECK(mic.drainForTest());
    }

    uint64_t allocs = 0U;
    {
        const GlobalZeroAllocScope scope;
        for (uint16_t seq = 2U; seq <= 11U; ++seq) {
            MicPacket* pkt = mic.claim();
            if (pkt != nullptr) {
                pkt->serial = 1U;
                pkt->gen = 1U;
                pkt->slot = 0;
                pkt->ctrlIdx = 0U;
                pkt->keyEpoch = 1U;
                pkt->seq = seq;
                pkt->length = static_cast<uint16_t>(opusLen);
                std::memcpy(pkt->bytes, opusPkt.data(), opusLen);
                mic.publish();
            }
        }
        (void)mic.drainForTest();
        allocs = scope.elapsed();
    }
    CHECK(allocs == 0U);
    CHECK(mic.counts().decoded >= 10U);
    CHECK(backend.micSamples.load() >= 10U * static_cast<uint64_t>(AUDIO_FRAME_SAMPLES));
}

// ── Subsystem 4: OutboundAudioRouter (ThreadRole::AudioWorker, real Opus) ────
void testOutboundAudioRouterZeroAlloc() {
    HotTable hot;
    RxEpoch rx;
    ZeroAllocGamepad backend;
    ZeroAllocClient client;
    NullLog log;
    satellite::audio::OpusCodecFactory codecs;

    // Pad 1: DualSense with speaker + haptic. Pad 2: Xbox without haptic -> rumble reduction.
    const auto audioCaps = static_cast<uint16_t>(static_cast<unsigned>(CAP_RUMBLE) |
                                                 static_cast<unsigned>(CAP_SPEAKER) |
                                                 static_cast<unsigned>(CAP_HAPTIC_AUDIO));
    bindHotPad(hot, 0, 0x44556677U, 0U, 1U, 1U, audioCaps);
    bindHotPad(hot, 1, 0x44556678U, 0U, 2U, 1U, CAP_RUMBLE);

    MicWorker mic(backend, log, hot, rx, &codecs);
    sess::BackendFeedbackRouter feedback(hot, rx, client, std::chrono::steady_clock::now());
    feedback.resetHotForSerial(1U, 1U);
    feedback.resetHotForSerial(2U, 1U);
    sess::OutboundAudioRouter router(hot, rx, client, mic, &codecs, feedback);
    router.stageCodecsForSerial(1U, false, true, true);

    // Non-silent 20 ms 48 kHz stereo waveform so silence suppression does not skip Opus encode.
    std::array<int16_t, static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS> stereo{};
    for (size_t i = 0U; i < static_cast<size_t>(AUDIO_FRAME_SAMPLES); ++i) {
        const auto s = static_cast<int16_t>(std::sin(static_cast<double>(i) * 0.15) * 12000.0);
        stereo[i * 2U] = s;
        stereo[i * 2U + 1U] = s;
    }

    // Warm up staged encoder adoption once.
    CHECK(router.handleSpeakerAudio(1U, stereo.data(), AUDIO_FRAME_SAMPLES, true));
    CHECK(router.handleHapticAudio(1U, stereo.data(), AUDIO_FRAME_SAMPLES, true));
    CHECK(router.handleHapticAudio(2U, stereo.data(), AUDIO_FRAME_SAMPLES, true));

    uint64_t allocs = 0U;
    {
        const ZeroAllocScope scope;
        for (int i = 0; i < 10; ++i) {
            (void)router.handleSpeakerAudio(1U, stereo.data(), AUDIO_FRAME_SAMPLES, true);
            (void)router.handleHapticAudio(1U, stereo.data(), AUDIO_FRAME_SAMPLES, true);
            (void)router.handleHapticAudio(2U, stereo.data(), AUDIO_FRAME_SAMPLES, true);
            feedback.handleRumbleFromBackend(1U, RumbleReport{8000U, 4000U, 100U});
        }
        allocs = scope.elapsed();
    }
    const AudioStreamCounts counts = router.counts();
    CHECK(allocs == 0U);
    CHECK(counts.speakerSent >= 11U);
    CHECK(counts.hapticSent >= 11U);
    CHECK(counts.hapticReducedToRumble >= 11U);
    CHECK(client.speakers.load() >= 11U);
    CHECK(client.haptics.load() >= 11U);
    CHECK(client.rumbles.load() >= 1U);
}

// ── Zero-Alloc In-Memory Socket for ScreenSender + CastRtpSender + ScreenReceiver ──
class ZeroAllocMediaSocket final : public scr::IMediaSocket {
  public:
    struct Packet {
        scr::MediaAddress from{};
        std::array<uint8_t, 2048> bytes{};
        uint16_t size = 0U;
    };

    std::atomic<uint64_t> sentCount{0};
    std::atomic<uint64_t> nativeSentCount{0};
    std::atomic<uint64_t> castSentCount{0};
    std::atomic<uint64_t> castStunSentCount{0};
    std::atomic<uint64_t> recvDelivered{0};
    // Captures the first outgoing native datagram (the PROBE knock) for test warmup.
    std::array<uint8_t, 2048> capturedNative{};
    std::atomic<size_t> capturedNativeLen{0};

    bool open(uint16_t port, std::string&) override {
        port_ = port == 0U ? 19880U : port;
        closing_.store(false, std::memory_order_release);
        return true;
    }
    uint16_t port() const noexcept override { return port_; }
    void stopReceiving() override {
        closing_.store(true, std::memory_order_release);
        rxWake_.notify();
    }
    void close() override { stopReceiving(); }

    bool injectIncoming(const scr::MediaAddress& from, std::span<const uint8_t> data) noexcept {
        if (data.size() > 2048U) { return false; }
        Packet* slot = rxRing_.claim();
        if (slot == nullptr) { return false; }
        slot->from = from;
        slot->size = static_cast<uint16_t>(data.size());
        std::memcpy(slot->bytes.data(), data.data(), data.size());
        rxRing_.publish();
        rxWake_.notify();
        return true;
    }

    scr::ReceiveOutcome receive(std::span<uint8_t> into,
                                scr::IncomingDatagram& out) noexcept override {
        while (true) {
            if (const Packet* pkt = rxRing_.front(); pkt != nullptr) {
                const size_t n = std::min(into.size(), static_cast<size_t>(pkt->size));
                std::memcpy(into.data(), pkt->bytes.data(), n);
                out.bytes = n;
                out.from = pkt->from;
                rxRing_.release();
                recvDelivered.fetch_add(1U, std::memory_order_relaxed);
                return scr::ReceiveOutcome::Datagram;
            }
            if (closing_.load(std::memory_order_acquire)) { return scr::ReceiveOutcome::Closing; }
            rxWake_.wait(std::chrono::steady_clock::now() + std::chrono::milliseconds(5));
        }
    }

    scr::SendOutcome send(std::span<const scr::OutgoingDatagram> run) noexcept override {
        scr::SendOutcome out;
        for (const scr::OutgoingDatagram& dg : run) {
            sentCount.fetch_add(1U, std::memory_order_relaxed);
            if (!dg.bytes.empty()) {
                if (dg.bytes[0] >= 192U) {
                    if (capturedNativeLen.load(std::memory_order_relaxed) == 0U &&
                        dg.bytes.size() <= capturedNative.size()) {
                        std::memcpy(capturedNative.data(), dg.bytes.data(), dg.bytes.size());
                        capturedNativeLen.store(dg.bytes.size(), std::memory_order_release);
                    }
                    nativeSentCount.fetch_add(1U, std::memory_order_relaxed);
                } else {
                    castSentCount.fetch_add(1U, std::memory_order_relaxed);
                    if (dg.bytes[0] <= 3U) {
                        castStunSentCount.fetch_add(1U, std::memory_order_relaxed);
                    }
                }
            }
            ++out.taken;
        }
        return out;
    }

    bool waitForRoom(std::chrono::microseconds) noexcept override { return true; }
    void setSendBuffer(size_t bytes) noexcept override { sendBuf_ = bytes; }
    size_t sendBufferBytes() const noexcept override { return sendBuf_; }
    void setDestinations(std::span<const scr::MediaAddress>) override {}

  private:
    uint16_t port_ = 19880U;
    size_t sendBuf_ = size_t{2} * size_t{1024} * size_t{1024};
    std::atomic<bool> closing_{false};
    satellite::TimedWake rxWake_;
    satellite::SpscRing<Packet, 128> rxRing_;
};

class ZeroAllocPicturePort final : public scr::IPicturePort {
  public:
    std::atomic<uint64_t> orderWakes{0};
    scr::PictureSupport support() override { return {}; }
    scr::PictureStartResult start(const scr::PictureStart&, scr::IPictureSink&) override {
        return {};
    }
    void orderChanged() noexcept override { orderWakes.fetch_add(1U, std::memory_order_relaxed); }
    void stop() override {}
    void setChangeCallback(std::function<void()>) override {}
};

size_t buildStunBindingRequest(std::string_view username, std::string_view password, uint32_t seq,
                               std::span<uint8_t> out) noexcept {
    const size_t userLen = username.size();
    const size_t userPadded = (userLen + 3U) & ~size_t{3U};
    // Attributes: USERNAME (4 + userPadded) + USE-CANDIDATE (4) + MESSAGE-INTEGRITY (24)
    const size_t bodyLen = (4U + userPadded) + 4U + 24U;
    const size_t total = cast::STUN_HEADER_BYTES + bodyLen;
    if (out.size() < total) { return 0U; }
    std::fill_n(out.data(), total, uint8_t{0});

    satellite::bits::storeBe16(out.data(), cast::STUN_BINDING_REQUEST);
    satellite::bits::storeBe16(out.data() + 2, static_cast<uint16_t>(bodyLen));
    satellite::bits::storeBe32(out.data() + 4, cast::STUN_MAGIC_COOKIE);
    satellite::bits::storeBe32(out.data() + 8, 0x5A5A0000U + seq);
    satellite::bits::storeBe32(out.data() + 12, 0x12345678U);
    satellite::bits::storeBe32(out.data() + 16, 0x9ABCDEF0U);

    size_t off = cast::STUN_HEADER_BYTES;
    satellite::bits::storeBe16(out.data() + off, 0x0006U); // USERNAME
    satellite::bits::storeBe16(out.data() + off + 2, static_cast<uint16_t>(userLen));
    std::memcpy(out.data() + off + 4, username.data(), userLen);
    off += 4U + userPadded;

    satellite::bits::storeBe16(out.data() + off, 0x0025U); // USE-CANDIDATE
    satellite::bits::storeBe16(out.data() + off + 2, 0U);
    off += 4U;

    const std::span<const uint8_t> keyBytes{reinterpret_cast<const uint8_t*>(password.data()),
                                            password.size()};
    const cast::HmacSha1Key hmac(keyBytes);
    const cast::Sha1Digest digest = hmac.mac(out.subspan(0U, off));
    satellite::bits::storeBe16(out.data() + off, 0x0008U); // MESSAGE-INTEGRITY
    satellite::bits::storeBe16(out.data() + off + 2, static_cast<uint16_t>(digest.size()));
    std::memcpy(out.data() + off + 4, digest.data(), digest.size());
    return total;
}

size_t buildRtcpReceiverReport(uint32_t senderSsrc, uint32_t mediaSsrc, uint32_t extHighSeq,
                               std::span<uint8_t> out) noexcept {
    // Minimal RFC 3550 RR with 1 report block = 32 bytes.
    if (out.size() < 32U) { return 0U; }
    std::fill_n(out.data(), 32U, uint8_t{0});
    out[0] = 0x81U; // V=2, P=0, RC=1
    out[1] = cast::RTCP_PT_RR;
    satellite::bits::storeBe16(out.data() + 2, 7U); // (32/4)-1
    satellite::bits::storeBe32(out.data() + 4, senderSsrc);
    satellite::bits::storeBe32(out.data() + 8, mediaSsrc);
    satellite::bits::storeBe32(out.data() + 16, extHighSeq);
    return 32U;
}

// Minimal valid Annex-B H.264 IDR frame (~4 KiB -> multiple native shards + FEC + multiple Cast
// RTP)
std::array<uint8_t, 4096> makeSampleH264Idr() {
    std::array<uint8_t, 4096> buf{};
    // SPS (type 7) + PPS (type 8) + IDR slice (type 5)
    static constexpr uint8_t HEADER[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0xDA, 0x02, 0x80, 0xF6, 0x80, 0x00,
        0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84,
    };
    std::memcpy(buf.data(), HEADER, sizeof(HEADER));
    for (size_t i = sizeof(HEADER); i < buf.size(); ++i) {
        buf[i] = static_cast<uint8_t>((i * 37U + 11U) & 0xFFU);
    }
    return buf;
}

bool waitAtomicAtLeast(const std::atomic<uint64_t>& counter, uint64_t target,
                       std::chrono::milliseconds timeout) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (counter.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() >= deadline) { return false; }
        std::this_thread::yield();
    }
    return true;
}

// ── Subsystems 5 & 6: ScreenSender + CastRtpSender + ScreenReceiver ──────────
void testScreenSenderAndReceiverZeroAlloc() {
    ZeroAllocMediaSocket socket;
    ZeroAllocPicturePort picPort;
    scr::ScreenLanes lanes(socket, scr::fastestGfKernel().multiplyAdd, {});
    std::string err;
    CHECK(lanes.start(0U, err));

    // Open 1 native lane (with FEC + sound + cursor)
    const uint32_t streamId = scr::nativeStreamId(77U);
    CryptoKey pairingKey{};
    scr::StreamSalt salt{};
    scr::ViewerSalt viewerSalt{};
    std::fill(pairingKey.begin(), pairingKey.end(), uint8_t{0x11});
    std::fill(salt.begin(), salt.end(), uint8_t{0x22});
    std::fill(viewerSalt.begin(), viewerSalt.end(), uint8_t{0x33});

    scr::MediaAddress nativePeer{};
    nativePeer.ipv4 = 0x0100007FU;
    nativePeer.port = 41001U;

    scr::LaneSetup nativeSetup{};
    nativeSetup.streamId = streamId;
    nativeSetup.cipher = scr::MediaCipher::ChaCha20Poly1305;
    nativeSetup.hostToClient = scr::deriveMediaKey(pairingKey, salt, viewerSalt,
                                                   scr::MediaDirection::HostToClient, streamId);
    nativeSetup.clientToHost = scr::deriveMediaKey(pairingKey, salt, viewerSalt,
                                                   scr::MediaDirection::ClientToHost, streamId);
    nativeSetup.viewer = nativePeer;
    nativeSetup.wireless = false;
    scr::ScreenLane* nativeLane = lanes.open(nativeSetup);
    CHECK(nativeLane != nullptr);

    scr::SendLimits nativeLimits{};
    nativeLimits.bitrate = {16'667U, 20'000'000ULL, 1'000'000ULL, 60'000'000ULL};
    nativeLimits.maxFrameBytes = scr::STREAM_MAX_FRAME_BYTES;
    nativeLimits.maxReferenceDistance = 8U;
    nativeLimits.parityEnabled = true;
    scr::PictureLink* nativeLink = lanes.setPicture(streamId, picPort, nativeLimits);
    CHECK(nativeLink != nullptr);
    lanes.setSound(streamId, true);

    // Open 1 Cast WebRTC lane (ICE-lite + AES-128-GCM SRTP/SRTCP)
    scr::MediaAddress castPeer{};
    castPeer.ipv4 = 0x0100007FU;
    castPeer.port = 41002U;

    scr::CastLaneSetup castSetup{};
    castSetup.id = 1U;
    castSetup.localUfrag = "satUfrag";
    castSetup.localPwd = "satelliteCastIcePassword0123456";
    castSetup.remoteUfrag = "tvUfrag";
    castSetup.videoSsrc = 0x10203040U;
    castSetup.audioSsrc = 0x50607080U;
    castSetup.hasAudio = true;
    castSetup.sound = true;
    scr::CastLane* castLane = lanes.openCast(castSetup);
    CHECK(castLane != nullptr);

    std::array<uint8_t, 16> srtpMasterKey{};
    std::array<uint8_t, cast::SRTP_GCM_SALT_BYTES> srtpMasterSalt{};
    std::fill(srtpMasterKey.begin(), srtpMasterKey.end(), uint8_t{0x5A});
    std::fill(srtpMasterSalt.begin(), srtpMasterSalt.end(), uint8_t{0xA5});

    auto sealer = satellite::net::SrtpSession::create(
        satellite::net::SrtpProfile::Aes128Gcm, srtpMasterKey, srtpMasterSalt,
        satellite::net::SrtpSession::Direction::Protect);
    auto opener = satellite::net::SrtpSession::create(
        satellite::net::SrtpProfile::Aes128Gcm, srtpMasterKey, srtpMasterSalt,
        satellite::net::SrtpSession::Direction::Unprotect);
    auto peerRtcpSealer = satellite::net::SrtpSession::create(
        satellite::net::SrtpProfile::Aes128Gcm, srtpMasterKey, srtpMasterSalt,
        satellite::net::SrtpSession::Direction::Protect);
    CHECK(sealer != nullptr && opener != nullptr && peerRtcpSealer != nullptr);
    lanes.installCastSrtp(1U, std::move(sealer), std::move(opener));

    scr::SendLimits castLimits = scr::castLimitsFor({scr::VideoCodec::H264, 1920U, 1080U, 60U}, 4U);
    scr::PictureLink* castLink = lanes.setCastPicture(1U, picPort, castLimits);
    CHECK(castLink != nullptr);
    lanes.setCastSound(1U, true);

    scr::MediaSealer clientSealer(scr::MediaCipher::ChaCha20Poly1305, nativeSetup.clientToHost,
                                  streamId);
    const auto sampleIdr = makeSampleH264Idr();

    auto feedLink = [&](scr::PictureLink* link) noexcept -> bool {
        const auto order = link->takeOrder(true);
        if (!order) { return false; }
        scr::EncodedPicture pic{};
        pic.frame = order->frame;
        pic.refFrame = order->refFrame;
        pic.annexB = sampleIdr;
        pic.capturedAt = std::chrono::steady_clock::now();
        pic.encodeUs = 1200U;
        link->onPicture(pic);
        return true;
    };

    // Cold warm-up: nominate Cast ICE peer via STUN AND answer native PROBE with PROBE_ACK
    // so both native (LifeState::Live) and Cast lanes actively stream video + audio!
    std::array<uint8_t, 128> stunBuf{};
    const size_t stunLen =
        buildStunBindingRequest("satUfrag:tvUfrag", castSetup.localPwd, 1U, stunBuf);
    CHECK(stunLen > 0U);
    CHECK(socket.injectIncoming(castPeer, {stunBuf.data(), stunLen}));

    // Wait for the native lane's initial PROBE knock, open it, and answer with PROBE_ACK.
    scr::MediaOpener clientOpener(scr::MediaCipher::ChaCha20Poly1305, nativeSetup.hostToClient,
                                  streamId);
    const auto probeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (socket.capturedNativeLen.load(std::memory_order_acquire) == 0U &&
           std::chrono::steady_clock::now() < probeDeadline) {
        std::this_thread::yield();
    }
    const size_t probeBytes = socket.capturedNativeLen.load(std::memory_order_acquire);
    CHECK(probeBytes > scr::MEDIA_OVERHEAD_BYTES);
    if (probeBytes > scr::MEDIA_OVERHEAD_BYTES) {
        std::array<uint8_t, 2048> probeCopy{};
        std::memcpy(probeCopy.data(), socket.capturedNative.data(), probeBytes);
        const auto opened = clientOpener.open({probeCopy.data(), probeBytes});
        CHECK(opened.has_value());
        if (opened) {
            const auto probe = scr::decodeProbe(opened->inner);
            CHECK(probe.has_value());
            if (probe) {
                std::array<uint8_t, scr::MEDIA_OVERHEAD_BYTES + scr::PROBE_ACK_BYTES> ackDg{};
                scr::ProbeAckMessage ack{};
                ack.probeId = probe->probeId;
                ack.datagramBytes = static_cast<uint16_t>(probeBytes);
                ack.token = probe->token;
                const size_t inner = scr::encodeProbeAck(
                    ack, std::span<uint8_t>(ackDg).subspan(scr::MEDIA_CLEAR_HEADER_BYTES));
                CHECK(inner == scr::PROBE_ACK_BYTES);
                CHECK(clientSealer.seal(ackDg).has_value());
                CHECK(socket.injectIncoming(nativePeer, ackDg));
            }
        }
    }

    const auto warmDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < warmDeadline) {
        (void)feedLink(nativeLink);
        (void)feedLink(castLink);
        if (nativeLane->status.opened.load(std::memory_order_acquire) &&
            lanes.counters().framesSent.load(std::memory_order_acquire) >= 1U &&
            socket.nativeSentCount.load(std::memory_order_acquire) >= 4U &&
            socket.castSentCount.load(std::memory_order_acquire) >= 4U &&
            castLane->nominated.load(std::memory_order_acquire).port == castPeer.port) {
            break;
        }
        std::this_thread::yield();
    }
    CHECK(nativeLane->status.opened.load());
    CHECK(socket.nativeSentCount.load() >= 4U);
    CHECK(socket.castSentCount.load() >= 4U);
    CHECK(castLane->nominated.load().port == castPeer.port);

    // Pre-build steady-state inbound datagrams BEFORE entering GlobalZeroAllocScope.
    constexpr size_t BATCH = 6U;
    std::array<std::array<uint8_t, scr::MEDIA_OVERHEAD_BYTES + scr::PING_BYTES>, BATCH>
        nativePings{};
    std::array<std::array<uint8_t, scr::MEDIA_OVERHEAD_BYTES + scr::REPORT_FIXED_BYTES>, BATCH>
        nativeReports{};
    std::array<std::array<uint8_t, 128>, BATCH> castStuns{};
    std::array<size_t, BATCH> castStunLens{};
    std::array<std::array<uint8_t, 32U + satellite::net::SrtpSession::MAX_SRTCP_OVERHEAD_BYTES>,
               BATCH>
        castSrtcps{};
    std::array<size_t, BATCH> castSrtcpLens{};

    for (size_t i = 0U; i < BATCH; ++i) {
        const size_t pLen = scr::encodePing(
            {static_cast<uint32_t>(10U + i), 2000ULL + i * 1000ULL},
            std::span<uint8_t>(nativePings[i]).subspan(scr::MEDIA_CLEAR_HEADER_BYTES));
        CHECK(pLen == scr::PING_BYTES);
        CHECK(clientSealer.seal(nativePings[i]).has_value());

        scr::ReportMessage rep{};
        rep.highestPacket = static_cast<uint32_t>(20U + i);
        rep.receivedPackets = static_cast<uint32_t>(20U + i);
        rep.ackFrame = static_cast<uint32_t>(i + 1U);
        rep.highestFrame = static_cast<uint32_t>(i + 1U);
        const size_t rLen = scr::encodeReport(
            rep, std::span<uint8_t>(nativeReports[i]).subspan(scr::MEDIA_CLEAR_HEADER_BYTES));
        CHECK(rLen == scr::REPORT_FIXED_BYTES);
        CHECK(clientSealer.seal(nativeReports[i]).has_value());

        castStunLens[i] = buildStunBindingRequest("satUfrag:tvUfrag", castSetup.localPwd,
                                                  static_cast<uint32_t>(10U + i), castStuns[i]);
        CHECK(castStunLens[i] > 0U);

        const size_t rrLen = buildRtcpReceiverReport(
            0x99887766U, castSetup.videoSsrc, static_cast<uint32_t>(100U + i), castSrtcps[i]);
        CHECK(rrLen == 32U);
        castSrtcpLens[i] = peerRtcpSealer->protectRtcp(castSrtcps[i], rrLen);
        CHECK(castSrtcpLens[i] > 32U);
    }

    const uint64_t nativeBefore = socket.nativeSentCount.load(std::memory_order_acquire);
    const uint64_t castBefore = socket.castSentCount.load(std::memory_order_acquire);
    const uint64_t stunSentBefore = socket.castStunSentCount.load(std::memory_order_acquire);
    const uint64_t recvBefore = socket.recvDelivered.load(std::memory_order_acquire);
    const uint64_t reportsBefore = lanes.counters().reportsReceived.load(std::memory_order_acquire);

    uint64_t allocs = 0U;
    size_t nativeFed = 0U;
    size_t castFed = 0U;
    bool allSent = false;
    bool allRecvd = false;
    {
        const GlobalZeroAllocScope scope;

        for (size_t i = 0U; i < BATCH; ++i) {
            (void)socket.injectIncoming(nativePeer, nativePings[i]);
            (void)socket.injectIncoming(nativePeer, nativeReports[i]);
            (void)socket.injectIncoming(castPeer, {castStuns[i].data(), castStunLens[i]});
            (void)socket.injectIncoming(castPeer, {castSrtcps[i].data(), castSrtcpLens[i]});

            if (scr::SoundPacket* sc = nativeLane->sound.claim(); sc != nullptr) {
                sc->size = 24U;
                sc->channels = 2U;
                sc->capturedAt = std::chrono::steady_clock::now();
                nativeLane->sound.publish();
            }
            if (scr::SoundPacket* csc = castLane->sound.claim(); csc != nullptr) {
                csc->size = 24U;
                csc->channels = 2U;
                csc->capturedAt = std::chrono::steady_clock::now();
                castLane->sound.publish();
            }
            if (scr::CursorPacket* cp = nativeLane->cursor.claim(); cp != nullptr) {
                cp->header.shapeGen = static_cast<uint16_t>(i + 1U);
                cp->header.x = static_cast<int16_t>(100 + static_cast<int>(i) * 5);
                cp->header.y = static_cast<int16_t>(200 + static_cast<int>(i) * 3);
                cp->header.flags = scr::CURSOR_FLAG_VISIBLE;
                cp->shapeSize = 0U;
                nativeLane->cursor.publish();
            }
            lanes.wakeSender();
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            if (nativeFed < 4U && feedLink(nativeLink)) { ++nativeFed; }
            if (castFed < 4U && feedLink(castLink)) { ++castFed; }
            allSent =
                (socket.nativeSentCount.load(std::memory_order_acquire) >= nativeBefore + 12U) &&
                (socket.castSentCount.load(std::memory_order_acquire) >= castBefore + 12U);
            allRecvd =
                (socket.recvDelivered.load(std::memory_order_acquire) >= recvBefore + BATCH * 4U);
            if (nativeFed >= 4U && castFed >= 4U && allSent && allRecvd) { break; }
            std::this_thread::yield();
        }

        (void)waitAtomicAtLeast(lanes.counters().reportsReceived, reportsBefore + BATCH,
                                std::chrono::milliseconds(500));
        (void)waitAtomicAtLeast(socket.castStunSentCount, stunSentBefore + BATCH,
                                std::chrono::milliseconds(500));

        allocs = scope.elapsed();
    }

    lanes.stop();

    CHECK(allocs == 0U);
    CHECK(nativeFed >= 4U);
    CHECK(castFed >= 4U);
    CHECK(allSent);
    CHECK(allRecvd);
    CHECK(lanes.counters().reportsReceived.load() >= reportsBefore + BATCH);
    CHECK(socket.castStunSentCount.load() >= stunSentBefore + BATCH);
    CHECK(lanes.counters().datagramsReceived.load() >= BATCH * 2U);
}

// ── Subsystem 7: FanoutPictureSink, PipelineOrderWakeHub, CursorLaneFanout,
//                 ExternalPictureSink, ExternalSoundSink ─────────────────────
class ZeroAllocSubSink final : public scr::IPictureSink {
  public:
    uint32_t nextFrame = 1U;
    uint64_t pictures = 0U;

    std::optional<scr::PictureOrder> takeOrder(bool) noexcept override {
        scr::PictureOrder o{};
        o.frame = nextFrame++;
        o.refFrame = (o.frame == 1U) ? 0U : (o.frame - 1U);
        o.bitsPerSecond = 20'000'000ULL;
        o.maxBytes = scr::STREAM_MAX_FRAME_BYTES;
        return o;
    }
    void onPicture(const scr::EncodedPicture&) noexcept override { ++pictures; }
    void onCannot() noexcept override {}
    void onLeftOut() noexcept override {}
    void onBlocked(bool) noexcept override {}
    void onFailed(scr::PictureStage, int64_t) noexcept override {}
};

class ZeroAllocEncodePipeline final : public scr::IEncodePipeline {
  public:
    uint64_t wakes = 0U;
    bool start(scr::IDisplayCaptureHub&, const scr::EncodePipelineStart&, scr::IPictureSink&,
               std::string&) override {
        return true;
    }
    void stop() noexcept override {}
    void setTargetBitrate(uint64_t) noexcept override {}
    void requestKeyframe() noexcept override {}
    void orderChanged() noexcept override { ++wakes; }
    bool running() const noexcept override { return true; }
};

class ZeroAllocExternalSink final : public scr::IExternalMediaSink {
  public:
    uint64_t videos = 0U;
    uint64_t audioSamples = 0U;

    void onExternalVideoFrame(const scr::EncodedPicture&) noexcept override { ++videos; }
    void onExternalAudioPcm5ms(const float*, size_t totalSamples) noexcept override {
        audioSamples += totalSamples;
    }
};

void testMediaFanoutAndExternalSinksZeroAlloc() {
    scr::FanoutPictureSink fanout;
    ZeroAllocSubSink sub1;
    ZeroAllocSubSink sub2;
    CHECK(fanout.addSubscriber(0xC0000001U, &sub1));
    CHECK(fanout.addSubscriber(0xC0000002U, &sub2));

    scr::PipelineOrderWakeHub wakeHub;
    ZeroAllocEncodePipeline pipe1;
    ZeroAllocEncodePipeline pipe2;
    wakeHub.registerPipeline(&pipe1);
    wakeHub.registerPipeline(&pipe2);

    scr::LaneSetup ls{};
    ls.streamId = scr::nativeStreamId(99U);
    ls.cipher = scr::MediaCipher::ChaCha20Poly1305;
    scr::ScreenLane cursorLane(ls);
    std::atomic<uint64_t> cursorWakes{0};
    scr::PictureLink::Wake wakeFn{[](void* p) noexcept {
                                      static_cast<std::atomic<uint64_t>*>(p)->fetch_add(
                                          1U, std::memory_order_relaxed);
                                  },
                                  &cursorWakes};
    scr::CursorLaneFanout cursorFanout;
    cursorFanout.setTarget(&cursorLane, wakeFn);

    ZeroAllocExternalSink extSink;
    scr::ExternalPictureSink extPic;
    extPic.reset(&extSink, 30'000'000ULL, 60U, scr::STREAM_MAX_FRAME_BYTES);
    scr::ExternalSoundSink extSound;
    extSound.reset(&extSink, 6U); // Discrete 5.1 surround path (AUD-8)

    std::array<uint8_t, 512> annexB{};
    annexB[3] = 0x01U;
    annexB[4] = 0x65U;

    std::array<float, scr::PC_SOUND_BLOCK_FRAMES * 2U> stereoPcm{};
    std::array<float, scr::PC_SOUND_BLOCK_FRAMES * 6U> surroundPcm{};
    const auto now = std::chrono::steady_clock::now();

    uint64_t allocs = 0U;
    {
        const ZeroAllocScope scope;
        for (int i = 0; i < 16; ++i) {
            if (const auto ord = fanout.takeOrder(true); ord) {
                scr::EncodedPicture pic{};
                pic.frame = ord->frame;
                pic.refFrame = ord->refFrame;
                pic.annexB = annexB;
                pic.capturedAt = now;
                fanout.onPicture(pic);
            }

            wakeHub.notifyAll();

            scr::CursorUpdate cu{};
            cu.x = static_cast<uint16_t>(640 + i);
            cu.y = static_cast<uint16_t>(360 + i);
            cu.visible = true;
            cursorFanout.onCursor(cu);

            if (const auto extOrd = extPic.takeOrder(true); extOrd) {
                scr::EncodedPicture pic{};
                pic.frame = extOrd->frame;
                pic.refFrame = extOrd->refFrame;
                pic.annexB = annexB;
                pic.capturedAt = now;
                extPic.onPicture(pic);
            }

            extSound.onSound(scr::PcSoundBlock{stereoPcm.data(), scr::PC_SOUND_BLOCK_SAMPLES}, now);
            scr::PcAudioBlock surround{};
            surround.interleaved = surroundPcm.data();
            surround.frames = static_cast<uint16_t>(scr::PC_SOUND_BLOCK_FRAMES);
            surround.channels = 6U;
            extSound.onAudio(surround, now);
        }
        allocs = scope.elapsed();
    }

    cursorFanout.clearTarget(&cursorLane);
    wakeHub.unregisterPipeline(&pipe1);
    wakeHub.unregisterPipeline(&pipe2);
    fanout.removeSubscriber(0xC0000001U);
    fanout.removeSubscriber(0xC0000002U);
    extPic.detachSink();
    extSound.detachSink();

    CHECK(allocs == 0U);
    CHECK(sub1.pictures == 16U && sub2.pictures == 16U);
    CHECK(pipe1.wakes == 16U && pipe2.wakes == 16U);
    CHECK(cursorWakes.load() == 16U);
    CHECK(extSink.videos == 16U);
    CHECK(extSink.audioSamples == 16U * scr::PC_SOUND_BLOCK_FRAMES * (6U + 6U));
}

} // namespace

int main() {
    try {
        if (sodium_init() < 0) {
            std::cerr << "sodium_init failed\n";
            return EXIT_FAILURE;
        }

        testSelfCheck();
        testHotInputDispatcherZeroAlloc();
        testPointerWorkerZeroAlloc();
        testMicWorkerZeroAlloc();
        testOutboundAudioRouterZeroAlloc();
        testScreenSenderAndReceiverZeroAlloc();
        testMediaFanoutAndExternalSinksZeroAlloc();

        if (gFailures != 0) {
            std::cerr << "test_allocation_laws: " << gFailures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_allocation_laws: OK (0 steady-state allocations across all 7 hot "
                     "subsystems)\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}

#endif // SATELLITE_ALLOC_TEST_UNDER_SANITIZER
