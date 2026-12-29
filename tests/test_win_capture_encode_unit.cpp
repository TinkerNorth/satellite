// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic GPU-less unit tests for WinDisplayCaptureHub + WinEncodePipeline
// covering all 16 M4 parity items + ERR-R4-01, ERR-R4-02, ERR-R4-06 in < 100 ms.

#ifdef _WIN32

#include "core/screen/win_picture_policy.h"
#include "platform/windows/screen/win_capture_source.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_encoder_factory.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::win;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

template <typename Pred> bool waitUntil(Pred&& pred, std::chrono::milliseconds limit = 1500ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}

// Scripted capture source verifying ERR-R4-01 thread affinity, WGC fallback,
// DxgiRecoveryState, RecreateDevice generation bumps, and cursor-only updates.
struct CaptureScript {
    std::mutex mtx;
    bool failDxgiWithUnsupported = false;
    bool allowWgcInit = true;
    bool allowRecreate = true;
    std::deque<DxgiAcquiredFrame> dxgiQueue;
    std::deque<WgcAcquiredFrame> wgcQueue;
    WinDisplaySnapshot disp{};
    HANDLE wgcEvent = nullptr;

    std::atomic<DWORD> initTid{0};
    std::atomic<DWORD> acquireTid{0};
    std::atomic<DWORD> shutdownTid{0};
    std::atomic<int> wgcInitCalls{0};
    std::atomic<int> switchToWgcCalls{0};
    std::atomic<int> recreateCalls{0};
    std::atomic<int> reacquireCalls{0};

    void pushDxgi(DxgiAcquiredFrame f) {
        const std::lock_guard<std::mutex> lk(mtx);
        dxgiQueue.push_back(std::move(f));
    }
    void pushWgc(WgcAcquiredFrame f) {
        HANDLE ev = nullptr;
        {
            const std::lock_guard<std::mutex> lk(mtx);
            wgcQueue.push_back(std::move(f));
            ev = wgcEvent;
        }
        if (ev != nullptr) SetEvent(ev);
    }
};

class FakeWinCaptureSource final : public IWinCaptureSource {
  public:
    explicit FakeWinCaptureSource(std::shared_ptr<CaptureScript> s) : script_(std::move(s)) {}

    void setWgcFrameArrivedEvent(HANDLE event) noexcept override {
        const std::lock_guard<std::mutex> lk(script_->mtx);
        script_->wgcEvent = event;
    }

    bool initializeDxgi(std::string& errorDetail, int64_t& errorCode, std::string_view,
                        bool) override {
        script_->initTid.store(GetCurrentThreadId(), std::memory_order_release);
        if (script_->failDxgiWithUnsupported) {
            errorDetail = "DXGI unsupported on hybrid GPU";
            errorCode = static_cast<int64_t>(DXGI_ERROR_UNSUPPORTED);
            return false;
        }
        usingWgc_ = false;
        return true;
    }

    bool initializeWgcFallback(std::string_view, std::string& errorDetail,
                               int64_t& errorCode) override {
        script_->wgcInitCalls.fetch_add(1, std::memory_order_relaxed);
        if (!script_->allowWgcInit) {
            errorDetail = "WGC init disabled";
            errorCode = static_cast<int64_t>(E_FAIL);
            return false;
        }
        usingWgc_ = true;
        return true;
    }

    bool switchToWgc(std::string& errorDetail, int64_t& errorCode) override {
        script_->switchToWgcCalls.fetch_add(1, std::memory_order_relaxed);
        return initializeWgcFallback({}, errorDetail, errorCode);
    }

    bool usingWgc() const noexcept override { return usingWgc_; }

    DxgiAcquiredFrame acquireDxgi(uint32_t) override {
        script_->acquireTid.store(GetCurrentThreadId(), std::memory_order_release);
        {
            const std::lock_guard<std::mutex> lk(script_->mtx);
            if (!script_->dxgiQueue.empty()) {
                DxgiAcquiredFrame f = std::move(script_->dxgiQueue.front());
                script_->dxgiQueue.pop_front();
                return f;
            }
        }
        std::this_thread::sleep_for(2ms);
        DxgiAcquiredFrame timeout;
        timeout.event = DxgiEvent::TimeoutNoUpdate;
        return timeout;
    }

    WgcAcquiredFrame acquireWgc() override {
        script_->acquireTid.store(GetCurrentThreadId(), std::memory_order_release);
        const std::lock_guard<std::mutex> lk(script_->mtx);
        if (!script_->wgcQueue.empty()) {
            WgcAcquiredFrame f = std::move(script_->wgcQueue.front());
            script_->wgcQueue.pop_front();
            return f;
        }
        return {};
    }

    bool reacquireDuplication(std::string&, int64_t&) override {
        script_->reacquireCalls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool recreateDevice(std::string& errorDetail, int64_t& errorCode) override {
        script_->recreateCalls.fetch_add(1, std::memory_order_relaxed);
        if (!script_->allowRecreate) {
            errorDetail = "recreate failed";
            errorCode = static_cast<int64_t>(DXGI_ERROR_DEVICE_REMOVED);
            return false;
        }
        return true;
    }

    ID3D11Device* device() const noexcept override { return nullptr; }
    ID3D11DeviceContext* context() const noexcept override { return nullptr; }
    const WinDisplaySnapshot& display() const noexcept override { return script_->disp; }

    void shutdown() noexcept override {
        script_->shutdownTid.store(GetCurrentThreadId(), std::memory_order_release);
    }

  private:
    std::shared_ptr<CaptureScript> script_;
    bool usingWgc_ = false;
};

struct EncoderScript {
    std::mutex mtx;
    bool rejectHdr10 = false;
    bool failNextInit = false;
    uint32_t failWidth = 0U;
    uint32_t maxRefDist = 1U;
    bool reportHdr10 = false;
    WinAdapterInfo secondaryAdapter{};
    bool hasSecondaryAdapter = false;
    std::vector<WinEncoderConfig> seenConfigs;
    std::atomic<int> encodeCalls{0};
};

class FakeWinVideoEncoder final : public IWinVideoEncoder {
  public:
    FakeWinVideoEncoder(WinEncoderBackend b, std::shared_ptr<EncoderScript> s)
        : backend_(b), script_(std::move(s)) {}

    WinEncoderBackend backend() const noexcept override { return backend_; }
    uint32_t maxReferenceDistance() const noexcept override { return script_->maxRefDist; }
    bool isHdr10() const noexcept override { return activeHdr10_; }

    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override {
        const std::lock_guard<std::mutex> lk(script_->mtx);
        script_->seenConfigs.push_back(cfg);
        if (script_->failNextInit) {
            script_->failNextInit = false;
            errorDetail = "injected init failure";
            errorCode = static_cast<int64_t>(E_FAIL);
            return false;
        }
        if (script_->failWidth != 0U && cfg.width == script_->failWidth) {
            errorDetail = "unsupported width";
            errorCode = static_cast<int64_t>(E_INVALIDARG);
            return false;
        }
        if (script_->rejectHdr10 && cfg.hdr10) {
            errorDetail = "HDR10 rejected";
            errorCode = static_cast<int64_t>(E_NOTIMPL);
            return false;
        }
        activeHdr10_ = cfg.hdr10 && script_->reportHdr10;
        return true;
    }

    WinEncodeOutput encode(const WinEncodeInput&) override {
        script_->encodeCalls.fetch_add(1, std::memory_order_relaxed);
        static constexpr uint8_t NAL[8] = {0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21};
        WinEncodeOutput out;
        out.status = WinEncodeStatus::Ok;
        out.annexB = NAL;
        return out;
    }

    void shutdown() noexcept override {}

  private:
    WinEncoderBackend backend_;
    std::shared_ptr<EncoderScript> script_;
    bool activeHdr10_ = false;
};

class FakeWinEncoderFactory final : public IWinEncoderFactory {
  public:
    explicit FakeWinEncoderFactory(std::shared_ptr<EncoderScript> s) : script_(std::move(s)) {}

    WinSystemProbeOutcome probeForAdapter(uint32_t luidLow, int32_t luidHigh,
                                          std::string_view) override {
        WinSystemProbeOutcome out;
        WinEncoderProbeResult p;
        p.backend = WinEncoderBackend::Nvenc;
        p.status = WinProbeStatus::Ready;
        p.adapterLuidLow = luidLow;
        p.adapterLuidHigh = luidHigh;
        p.codecCount = 2U;
        p.codecs[0] = HostEncoder{VideoCodec::H264, 3840U, 2160U, false, false};
        p.codecs[1] = HostEncoder{VideoCodec::Hevc, 3840U, 2160U, true, false};
        out.probes.push_back(p);
        out.choice.backend = WinEncoderBackend::Nvenc;
        out.choice.reason = PictureReason::None;
        out.choice.adapterLuidLow = luidLow;
        out.choice.adapterLuidHigh = luidHigh;
        return out;
    }

    bool resolveAdapterByIndex(uint32_t adapterIndex, WinAdapterInfo& outAdapter) override {
        if (adapterIndex == 1U && script_->hasSecondaryAdapter) {
            outAdapter = script_->secondaryAdapter;
            return true;
        }
        return false;
    }

    std::unique_ptr<IWinVideoEncoder> createEncoder(WinEncoderBackend backend) override {
        return std::make_unique<FakeWinVideoEncoder>(backend, script_);
    }

  private:
    std::shared_ptr<EncoderScript> script_;
};

class RecordingSink final : public IPictureSink {
  public:
    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
        ++takeOrderCalls;
        if (pendingRepair.exchange(false, std::memory_order_acq_rel)) {
            PictureOrder ord;
            ord.kind = PictureOrderKind::Repair;
            ord.frame = ++nextFrame;
            ord.refFrame = 1U;
            ord.bitsPerSecond = 20'000'000ULL;
            ord.maxBytes = STREAM_MAX_FRAME_BYTES;
            return ord;
        }
        if (!fresh) return std::nullopt;
        PictureOrder ord;
        ord.kind = (nextFrame == 0U) ? PictureOrderKind::Keyframe : PictureOrderKind::Next;
        ord.frame = ++nextFrame;
        ord.refFrame = (ord.kind == PictureOrderKind::Keyframe) ? 0U : (ord.frame - 1U);
        ord.bitsPerSecond = 20'000'000ULL;
        ord.maxBytes = STREAM_MAX_FRAME_BYTES;
        return ord;
    }

    void onPicture(const EncodedPicture& pic) noexcept override {
        lastHdr10.store(pic.hdr10, std::memory_order_release);
        pictures.fetch_add(1, std::memory_order_acq_rel);
    }
    void onCannot() noexcept override { cannotCalls.fetch_add(1, std::memory_order_acq_rel); }
    void onLeftOut() noexcept override {}
    void onBlocked(bool blocked) noexcept override {
        lastBlocked.store(blocked, std::memory_order_release);
        if (blocked) {
            blockedTrueCalls.fetch_add(1, std::memory_order_acq_rel);
        } else {
            blockedFalseCalls.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    void onFailed(PictureStage stage, int64_t code) noexcept override {
        failedStage.store(static_cast<int>(stage), std::memory_order_release);
        failedCode.store(code, std::memory_order_release);
        failedCalls.fetch_add(1, std::memory_order_acq_rel);
    }

    std::atomic<uint32_t> takeOrderCalls{0};
    std::atomic<uint32_t> pictures{0};
    std::atomic<uint32_t> cannotCalls{0};
    std::atomic<uint32_t> blockedTrueCalls{0};
    std::atomic<uint32_t> blockedFalseCalls{0};
    std::atomic<bool> lastBlocked{false};
    std::atomic<bool> lastHdr10{false};
    std::atomic<uint32_t> failedCalls{0};
    std::atomic<int> failedStage{-1};
    std::atomic<int64_t> failedCode{0};
    std::atomic<bool> pendingRepair{false};
    uint32_t nextFrame = 0U;
};

class RecordingCursorSink final : public ICursorSink {
  public:
    void onCursor(const CursorUpdate& u) noexcept override {
        lastX.store(u.x, std::memory_order_release);
        lastY.store(u.y, std::memory_order_release);
        count.fetch_add(1, std::memory_order_acq_rel);
    }
    std::atomic<uint32_t> count{0};
    std::atomic<uint16_t> lastX{0};
    std::atomic<uint16_t> lastY{0};
};

WinDisplaySnapshot makeDefaultDisplay() {
    WinDisplaySnapshot d;
    d.hasDisplay = true;
    d.displayId = "disp:primary";
    d.width = 1920U;
    d.height = 1080U;
    d.refreshHz = 60U;
    d.displayAdapter.luidLow = 0x1111U;
    d.displayAdapter.luidHigh = 0;
    d.displayAdapter.deviceId = 0x2684U;
    d.masteringMetadata.maxMasteringLuminance = 12'000'000U;
    d.masteringMetadata.maxContentLightLevel = 1200U;
    return d;
}

DxgiAcquiredFrame makeDxgiFrame(bool freshPicture, int32_t cursorX = 100, int32_t cursorY = 200) {
    DxgiAcquiredFrame f;
    f.event = DxgiEvent::FrameAcquired;
    f.freshPicture = freshPicture;
    f.capturedAt = std::chrono::steady_clock::now();
    f.width = 1920U;
    f.height = 1080U;
    f.cursor.visible = true;
    f.cursor.x = cursorX;
    f.cursor.y = cursorY;
    return f;
}

void testSingleThreadOwnershipAndWgcInitFallback() {
    auto script = std::make_shared<CaptureScript>();
    script->disp = makeDefaultDisplay();
    script->failDxgiWithUnsupported = true;

    const DWORD callerTid = GetCurrentThreadId();
    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(script));
    DisplayCaptureHubStart spec;
    spec.sourceId = "primary";
    std::string err;
    CHECK(hub.start(spec, err));
    CHECK(script->wgcInitCalls.load() == 1);

    WgcAcquiredFrame wf;
    wf.hasFrame = true;
    wf.width = 1920U;
    wf.height = 1080U;
    wf.capturedAt = std::chrono::steady_clock::now();
    script->pushWgc(wf);

    CHECK(waitUntil([&] { return hub.latestFrameSequence() > 0ULL; }));
    hub.stop();

    // ERR-R4-01: init, acquire, and shutdown ALL executed on captureThread_ (!= callerTid).
    const DWORD initTid = script->initTid.load();
    const DWORD acqTid = script->acquireTid.load();
    const DWORD shutTid = script->shutdownTid.load();
    CHECK(initTid != 0U && initTid != callerTid);
    CHECK(initTid == acqTid);
    CHECK(initTid == shutTid);
}

void testDxgiRecoveryBlockedRecreateGenerationAndFatalError() {
    auto capScript = std::make_shared<CaptureScript>();
    capScript->disp = makeDefaultDisplay();
    auto encScript = std::make_shared<EncoderScript>();
    FakeWinEncoderFactory factory(encScript);

    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(capScript));
    DisplayCaptureHubStart hubSpec;
    hubSpec.sourceId = "primary";
    std::string err;
    CHECK(hub.start(hubSpec, err));
    const uint64_t gen1 = hub.generation();
    CHECK(gen1 == 1ULL);

    RecordingSink sink;
    WinEncodePipeline pipe(&factory);
    EncodePipelineStart pipeSpec;
    pipeSpec.video = {VideoCodec::H264, 1920U, 1080U, 60U};
    pipeSpec.video.cursorChannel = true;
    CHECK(pipe.start(hub, pipeSpec, sink, err));

    // Frame-0 deadlock guard: takeOrder must NOT be called before Frame 0 arrives!
    std::this_thread::sleep_for(15ms);
    CHECK(sink.takeOrderCalls.load() == 0U);
    CHECK(!canPollWinPictureOrder(false));
    CHECK(canPollWinPictureOrder(true));

    // Push Frame 0 -> pipeline produces Frame 1.
    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(waitUntil([&] { return sink.pictures.load() >= 1U; }));

    // Item 5: AccessDeniedSecureDesktop -> onBlocked(true), then FrameAcquired -> onBlocked(false).
    DxgiAcquiredFrame uac;
    uac.event = DxgiEvent::AccessDeniedSecureDesktop;
    capScript->pushDxgi(uac);
    CHECK(waitUntil([&] { return sink.blockedTrueCalls.load() >= 1U && sink.lastBlocked.load(); }));

    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(
        waitUntil([&] { return sink.blockedFalseCalls.load() >= 1U && !sink.lastBlocked.load(); }));

    // ERR-R4-02 + Item 5: DeviceRemoved -> RecreateDevice bumps generation_ and pipeline reopens!
    DxgiAcquiredFrame devRemoved;
    devRemoved.event = DxgiEvent::DeviceRemoved;
    capScript->pushDxgi(devRemoved);
    CHECK(waitUntil([&] { return hub.generation() > gen1; }));
    const uint32_t picsBeforeGen2 = sink.pictures.load();
    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(waitUntil([&] { return sink.pictures.load() > picsBeforeGen2; }));

    // Item 6: fatal capture error immediately notifies sink_->onFailed(Capture, code).
    DxgiAcquiredFrame fatal;
    fatal.event = DxgiEvent::FatalError;
    fatal.errorCode = static_cast<int64_t>(0x887A0005LL);
    capScript->pushDxgi(fatal);
    CHECK(waitUntil([&] { return sink.failedCalls.load() >= 1U; }));
    CHECK(sink.failedStage.load() == static_cast<int>(PictureStage::Capture));
    CHECK(sink.failedCode.load() == static_cast<int64_t>(0x887A0005LL));

    pipe.stop();
    hub.stop();
}

void testEmbeddedCursorWakeErrR406() {
    auto capScript = std::make_shared<CaptureScript>();
    capScript->disp = makeDefaultDisplay();
    auto encScript = std::make_shared<EncoderScript>();
    FakeWinEncoderFactory factory(encScript);

    RecordingCursorSink cursorSink;
    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(capScript));
    hub.setCursorSink(&cursorSink);
    DisplayCaptureHubStart hubSpec;
    hubSpec.sourceId = "primary";
    hubSpec.cursorChannel = true;
    std::string err;
    CHECK(hub.start(hubSpec, err));

    // Attach embedded-cursor consumer (!cursorChannel, e.g. Cast or GameStream).
    RecordingSink embeddedSink;
    WinEncodePipeline embeddedPipe(&factory);
    EncodePipelineStart embeddedSpec;
    embeddedSpec.video = {VideoCodec::H264, 1920U, 1080U, 60U};
    embeddedSpec.video.cursorChannel = false;
    CHECK(embeddedPipe.start(hub, embeddedSpec, embeddedSink, err));

    // Attach cursor-channel consumer (cursorChannel = true).
    RecordingSink sepCursorSink;
    WinEncodePipeline sepCursorPipe(&factory);
    EncodePipelineStart sepSpec;
    sepSpec.video = {VideoCodec::H264, 1920U, 1080U, 60U};
    sepSpec.video.cursorChannel = true;
    CHECK(sepCursorPipe.start(hub, sepSpec, sepCursorSink, err));

    // Initial full frame delivers to both pipelines.
    capScript->pushDxgi(makeDxgiFrame(true, 100, 100));
    CHECK(waitUntil(
        [&] { return embeddedSink.pictures.load() >= 1U && sepCursorSink.pictures.load() >= 1U; }));
    const uint32_t embBefore = embeddedSink.pictures.load();
    const uint32_t sepBefore = sepCursorSink.pictures.load();

    // Cursor-only DXGI update (freshPicture == false):
    //   - cursorSink receives cursor update
    //   - embeddedPipe (!cursorChannel) wakes and re-encodes updated cursor
    //   - sepCursorPipe (cursorChannel == true) does NOT redundantly re-encode!
    capScript->pushDxgi(makeDxgiFrame(false, 420, 310));
    CHECK(waitUntil(
        [&] { return cursorSink.count.load() >= 2U && cursorSink.lastX.load() == 420U; }));
    CHECK(waitUntil([&] { return embeddedSink.pictures.load() > embBefore; }));
    std::this_thread::sleep_for(20ms);
    CHECK(sepCursorSink.pictures.load() == sepBefore);

    sepCursorPipe.stop();
    embeddedPipe.stop();
    hub.stop();
}

void testEncoderFidelityHdrDowngradeRepairGuardReconfigureAndCrossAdapter() {
    auto capScript = std::make_shared<CaptureScript>();
    capScript->disp = makeDefaultDisplay();
    auto encScript = std::make_shared<EncoderScript>();
    encScript->rejectHdr10 = true;
    encScript->reportHdr10 = false;
    encScript->maxRefDist = 1U;
    encScript->hasSecondaryAdapter = true;
    encScript->secondaryAdapter.luidLow = 0x2222U;
    encScript->secondaryAdapter.luidHigh = 0;
    encScript->secondaryAdapter.deviceId = 0x744CU;
    FakeWinEncoderFactory factory(encScript);

    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(capScript));
    DisplayCaptureHubStart hubSpec;
    hubSpec.sourceId = "primary";
    std::string err;
    CHECK(hub.start(hubSpec, err));

    // Request HEVC HDR10 under HdrMode::Auto on adapterIndex=1 -> HDR10 fails, auto-retries SDR!
    RecordingSink sink;
    WinEncodePipeline pipe(&factory);
    EncodePipelineStart spec;
    spec.video = {VideoCodec::Hevc, 1920U, 1080U, 60U, /*hdr10=*/true};
    spec.video.cursorChannel = true;
    spec.adapterIndex = 1U;
    spec.hdrMode = HdrMode::Auto;
    CHECK(pipe.start(hub, spec, sink, err));

    // Check hdr10Metadata + secondary adapter LUID/deviceId were forwarded (Items 10 & 11).
    {
        const std::lock_guard<std::mutex> lk(encScript->mtx);
        CHECK(encScript->seenConfigs.size() >= 2U);
        if (!encScript->seenConfigs.empty()) {
            const WinEncoderConfig& activeCfg = encScript->seenConfigs.back();
            CHECK(!activeCfg.hdr10);
            CHECK(activeCfg.hdr10Metadata.maxMasteringLuminance == 12'000'000U);
            CHECK(activeCfg.hdr10Metadata.maxContentLightLevel == 1200U);
            CHECK(activeCfg.adapterLuidLow == 0x2222U);
            CHECK(activeCfg.adapterDeviceId == 0x744CU);
        }
    }

    // Item 11 bugfix: pic.hdr10 must stamp encoder_->isHdr10() (false!), NOT spec.video.hdr10!
    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(waitUntil([&] { return sink.pictures.load() >= 1U; }));
    CHECK(!sink.lastHdr10.load());

    // Item 12: Repair order with maxReferenceDistance() <= 1 triggers sink_->onCannot().
    sink.pendingRepair.store(true, std::memory_order_release);
    pipe.orderChanged();
    CHECK(waitUntil([&] { return sink.cannotCalls.load() >= 1U; }));

    // Item 9: in-place reconfigure() Applied, then RolledBack (RES-7) on injected failure!
    EncodePipelineStart nextSpec = spec;
    nextSpec.video = {VideoCodec::H264, 2560U, 1440U, 120U, false};
    nextSpec.hdrMode = HdrMode::Sdr;
    CHECK(pipe.reconfigure(nextSpec, err) == PipelineReconfigureResult::Applied);

    encScript->failWidth = 3840U;
    EncodePipelineStart badSpec = nextSpec;
    badSpec.video = {VideoCodec::H264, 3840U, 2160U, 120U, false};
    CHECK(pipe.reconfigure(badSpec, err) == PipelineReconfigureResult::RolledBack);
    CHECK(pipe.running());
    const uint32_t picsAfterRollback = sink.pictures.load();
    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(waitUntil([&] { return sink.pictures.load() > picsAfterRollback; }));

    pipe.stop();
    hub.stop();
}

class FakeDirectFrameConsumer final : public IDirectFrameConsumer {
  public:
    bool onDirectAttach(ID3D11Device*, ID3D11DeviceContext*, const DisplayCaptureHubInfo&,
                        std::string&) override {
        attachCount.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
    void onDirectDetach() noexcept override { detachCount.fetch_add(1, std::memory_order_acq_rel); }
    bool onDirectFrame(ID3D11Texture2D*, const CapturedFrameMetaCopy& meta, bool freshPicture,
                       const CursorOverlay&, bool, CursorShapeKind, uint32_t, uint32_t, uint32_t,
                       std::span<const uint8_t>) noexcept override {
        lastWidth.store(meta.width, std::memory_order_release);
        lastHeight.store(meta.height, std::memory_order_release);
        lastFresh.store(freshPicture, std::memory_order_release);
        frameCount.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
    bool onDirectIdleTick() noexcept override { return true; }
    void onDirectBlocked(bool blocked) noexcept override {
        lastBlocked.store(blocked, std::memory_order_release);
        blockedCount.fetch_add(1, std::memory_order_acq_rel);
    }
    void onDirectFatal(int64_t code) noexcept override {
        lastFatalCode.store(code, std::memory_order_release);
        if (onFatalHook) { onFatalHook(); }
        fatalCount.fetch_add(1, std::memory_order_release);
    }
    bool promoteToSharedRing() override { return true; }

    std::atomic<int> attachCount{0};
    std::atomic<int> detachCount{0};
    std::atomic<int> frameCount{0};
    std::atomic<uint32_t> lastWidth{0};
    std::atomic<uint32_t> lastHeight{0};
    std::atomic<bool> lastFresh{false};
    std::atomic<int> blockedCount{0};
    std::atomic<bool> lastBlocked{false};
    std::atomic<int> fatalCount{0};
    std::atomic<int64_t> lastFatalCode{0};
    std::function<void()> onFatalHook;
};

void testBlk01ConcurrentAcquireAndRingSwapNoDeadlock() {
    auto capScript = std::make_shared<CaptureScript>();
    capScript->disp = makeDefaultDisplay();

    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(capScript));
    DisplayCaptureHubStart spec;
    spec.sourceId = "primary";
    std::string err;
    CHECK(hub.start(spec, err));

    std::atomic<bool> stopReader{false};
    std::atomic<uint64_t> acquired{0ULL};
    std::thread reader([&] {
        while (!stopReader.load(std::memory_order_acquire)) {
            CapturedFrameMetaCopy meta{};
            uint32_t slot = 0U;
            if (hub.acquireLatestSlot(0ULL, slot, meta)) {
                acquired.fetch_add(1ULL, std::memory_order_relaxed);
                hub.releaseSlot(slot);
            } else {
                std::this_thread::yield();
            }
        }
    });

    // Trigger 60 rapid resolution swaps -> 60 allocateSharedRing() + drainAllSlotReaders()
    // calls while reader thread hammers acquireLatestSlot() concurrently!
    for (int i = 0; i < 60; ++i) {
        DxgiAcquiredFrame f = makeDxgiFrame(true);
        f.width = (i % 2 == 0) ? 1280U : 1920U;
        f.height = (i % 2 == 0) ? 720U : 1080U;
        capScript->pushDxgi(f);
    }
    CHECK(waitUntil([&] { return hub.generation() >= 60ULL; }, 5000ms));

    // Also exercise releaseSharedRing() while reader thread is still active!
    hub.stop();
    stopReader.store(true, std::memory_order_release);
    reader.join();
    CHECK(acquired.load() > 0ULL);
}

void testBlk03DirectFatalRecreateAndTeardownNoUaf() {
    // 1. RecreateDevice failure must invoke BOTH onDirectDetach() AND onDirectFatal(code),
    //    and a concurrent unbindDirectSingleConsumer() triggered from onDirectFatal must not UAF!
    {
        auto capScript = std::make_shared<CaptureScript>();
        capScript->disp = makeDefaultDisplay();
        capScript->allowRecreate = false;

        WinDisplayCaptureHub hub(nullptr, {}, {},
                                 std::make_unique<FakeWinCaptureSource>(capScript));
        DisplayCaptureHubStart spec;
        spec.sourceId = "primary";
        std::string err;
        CHECK(hub.start(spec, err));

        UniqueHandle orderEv(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        FakeDirectFrameConsumer consumer;
        std::thread unbindThread;
        consumer.onFatalHook = [&] {
            unbindThread = std::thread([&] { hub.unbindDirectSingleConsumer(&consumer); });
        };
        CHECK(hub.tryBindDirectSingleConsumer(&consumer, orderEv.get(), err));
        CHECK(consumer.attachCount.load() == 1);

        DxgiAcquiredFrame devRemoved;
        devRemoved.event = DxgiEvent::DeviceRemoved;
        capScript->pushDxgi(devRemoved);

        CHECK(waitUntil([&] { return consumer.fatalCount.load() == 1; }));
        CHECK(consumer.detachCount.load() == 1);
        CHECK(consumer.lastFatalCode.load() == static_cast<int64_t>(DXGI_ERROR_DEVICE_REMOVED));
        if (unbindThread.joinable()) unbindThread.join();
        hub.stop();
    }

    // 2. hub.stop() while bound must finish onDirectDetach() strictly before stop() returns!
    {
        auto capScript = std::make_shared<CaptureScript>();
        capScript->disp = makeDefaultDisplay();

        WinDisplayCaptureHub hub(nullptr, {}, {},
                                 std::make_unique<FakeWinCaptureSource>(capScript));
        DisplayCaptureHubStart spec;
        spec.sourceId = "primary";
        std::string err;
        CHECK(hub.start(spec, err));

        UniqueHandle orderEv(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        FakeDirectFrameConsumer consumer;
        CHECK(hub.tryBindDirectSingleConsumer(&consumer, orderEv.get(), err));
        hub.stop();
        CHECK(consumer.detachCount.load() == 1);
    }
}

void testBlk04DirectStaticDesktopFrame0ReplayAndPromotion() {
    auto capScript = std::make_shared<CaptureScript>();
    capScript->disp = makeDefaultDisplay();

    WinDisplayCaptureHub hub(nullptr, {}, {}, std::make_unique<FakeWinCaptureSource>(capScript));
    DisplayCaptureHubStart spec;
    spec.sourceId = "primary";
    std::string err;
    CHECK(hub.start(spec, err));

    // Push Frame 0 (1920x1080) BEFORE binding direct consumer (simulates idle static desktop).
    capScript->pushDxgi(makeDxgiFrame(true));
    CHECK(waitUntil([&] { return hub.latestFrameSequence() >= 1ULL; }));

    // Transition 1 (Initial connect on static desktop): Bind replays cached Frame 0 immediately!
    UniqueHandle orderEv(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    FakeDirectFrameConsumer consumer;
    CHECK(hub.tryBindDirectSingleConsumer(&consumer, orderEv.get(), err));
    CHECK(consumer.frameCount.load() == 1);
    CHECK(consumer.lastWidth.load() == 1920U && consumer.lastHeight.load() == 1080U);
    CHECK(consumer.lastFresh.load());

    // Push Frame 1 (2560x1440) while direct consumer is bound.
    DxgiAcquiredFrame f1 = makeDxgiFrame(true);
    f1.width = 2560U;
    f1.height = 1440U;
    capScript->pushDxgi(f1);
    CHECK(waitUntil(
        [&] { return consumer.frameCount.load() == 2 && consumer.lastWidth.load() == 2560U; }));

    // Transition 2 (Direct-mode reconfigure on static desktop): Unbind + re-Bind replays Frame 1!
    hub.unbindDirectSingleConsumer(&consumer);
    CHECK(hub.tryBindDirectSingleConsumer(&consumer, orderEv.get(), err));
    CHECK(consumer.frameCount.load() == 3);
    CHECK(consumer.lastWidth.load() == 2560U && consumer.lastHeight.load() == 1440U);

    // Push Frame 2 (3840x2160) while direct consumer is bound.
    DxgiAcquiredFrame f2 = makeDxgiFrame(true);
    f2.width = 3840U;
    f2.height = 2160U;
    capScript->pushDxgi(f2);
    CHECK(waitUntil(
        [&] { return consumer.frameCount.load() == 4 && consumer.lastWidth.load() == 3840U; }));

    // Transition 3a (1 -> 2 promoteToSharedRing after resolution change on static desktop):
    // Unbind reallocates the shared ring to 3840x2160 and publishes Frame 2 immediately!
    const uint64_t genBeforeUnbind = hub.generation();
    hub.unbindDirectSingleConsumer(&consumer);
    CHECK(hub.generation() > genBeforeUnbind);
    CHECK(hub.latestFrameSequence() >= 1ULL);
    CapturedFrameMetaCopy meta{};
    uint32_t slot = 0U;
    CHECK(hub.acquireLatestSlot(0ULL, slot, meta));
    CHECK(meta.width == 3840U && meta.height == 2160U && meta.ringGeneration == hub.generation());
    hub.releaseSlot(slot);

    // Transition 3b (1 -> 2 promoteToSharedRing at SAME resolution on static desktop):
    // Re-bind, capture Frame 3 at 3840x2160, unbind -> latestFrameSequence() advances on same gen!
    CHECK(hub.tryBindDirectSingleConsumer(&consumer, orderEv.get(), err));
    DxgiAcquiredFrame f3 = makeDxgiFrame(true);
    f3.width = 3840U;
    f3.height = 2160U;
    const int beforeF3 = consumer.frameCount.load();
    capScript->pushDxgi(f3);
    CHECK(waitUntil([&] { return consumer.frameCount.load() > beforeF3; }));
    const uint64_t seqBeforeSameResUnbind = hub.latestFrameSequence();
    hub.unbindDirectSingleConsumer(&consumer);
    CHECK(hub.latestFrameSequence() > seqBeforeSameResUnbind);
    CHECK(hub.acquireLatestSlot(seqBeforeSameResUnbind, slot, meta));
    CHECK(meta.width == 3840U && meta.height == 2160U);
    hub.releaseSlot(slot);

    hub.stop();
}

} // namespace

int main() {
    try {
        testSingleThreadOwnershipAndWgcInitFallback();
        testDxgiRecoveryBlockedRecreateGenerationAndFatalError();
        testEmbeddedCursorWakeErrR406();
        testEncoderFidelityHdrDowngradeRepairGuardReconfigureAndCrossAdapter();
        testBlk01ConcurrentAcquireAndRingSwapNoDeadlock();
        testBlk03DirectFatalRecreateAndTeardownNoUaf();
        testBlk04DirectStaticDesktopFrame0ReplayAndPromotion();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_win_capture_encode_unit: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}

#else
int main() { return 0; }
#endif
