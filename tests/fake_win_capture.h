// SPDX-License-Identifier: LGPL-3.0-or-later
// Stand-ins for the PC's screen and its encoders, for WinDisplayCaptureHub and WinEncodePipeline:
// a capture source that shows what a script says, and an encoder that answers with a few bytes.
#pragma once

#include "core/screen/win_picture_policy.h"
#include "platform/windows/screen/win_capture_source.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_encoder_factory.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace satellite::screen::win::test {

// What the screen shows and how looking at it goes, for a FakeWinCaptureSource.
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
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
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

inline WinDisplaySnapshot makeDefaultDisplay() {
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

inline DxgiAcquiredFrame makeDxgiFrame(bool freshPicture, int32_t cursorX = 100,
                                       int32_t cursorY = 200) {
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

} // namespace satellite::screen::win::test
