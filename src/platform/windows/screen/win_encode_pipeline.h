// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows per-profile IEncodePipeline: owns an isolated ID3D11Device5 +
// ID3D11DeviceContext4 + D3D11Converter + hardware/software encoder so N
// concurrent viewers consume the same WinDisplayCaptureHub GPU textures in
// parallel with zero D3D11 context contention and zero CPU pixel copies.
//
// Binding invariants:
//   - ERR-R4-02: Checks lock-free hub_->generation() and seqlock meta.ringGeneration
//     before GPU Wait/convert (zero per-frame heap alloc, zero TOCTOU ring race).
//   - ERR-R4-06: Registers as embeddedCursorConsumer on hub_ when !cursorChannel
//     and re-composites cursor-only updates cleanly.
//   - Parity items 3, 5, 6, 9, 10, 11, 12, 14: MMCSS/MTA, blocked/fatal propagation,
//     in-place reconfigure() + RES-7 rollback, cross-adapter adapterIndex transfer,
//     vendor-ordered probing + hdr10Metadata + adapterDeviceId + pic.hdr10 = encoder_->isHdr10()
//     + HdrMode::Auto SDR downgrade, Repair LTR guard, canPollWinPictureOrder.
//   - Law A4: Zero TrackedMutex / std::mutex / std::condition_variable.
#pragma once

#ifdef _WIN32

#include "core/screen/display_capture_hub.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_encoder_factory.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <d3d11_4.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace satellite::screen::win {

class WinEncodePipeline final : public IEncodePipeline, private IDirectFrameConsumer {
  public:
    explicit WinEncodePipeline(IWinEncoderFactory* encoderFactory = nullptr) noexcept
        : encoderFactory_(encoderFactory != nullptr ? encoderFactory : &defaultFactory_) {}
    ~WinEncodePipeline() override { stop(); }
    WinEncodePipeline(const WinEncodePipeline&) = delete;
    WinEncodePipeline& operator=(const WinEncodePipeline&) = delete;

    bool start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec, IPictureSink& sink,
               std::string& errorDetail) override;
    PipelineReconfigureResult reconfigure(const EncodePipelineStart& next,
                                          std::string& errorDetail) override;
    void stop() noexcept override;
    void setTargetBitrate(uint64_t bps) noexcept override {
        targetBps_.store(bps, std::memory_order_release);
    }
    void requestKeyframe() noexcept override {
        keyframeRequested_.store(true, std::memory_order_release);
        if (orderEvent_) SetEvent(orderEvent_.get());
    }
    void orderChanged() noexcept override {
        if (orderEvent_) SetEvent(orderEvent_.get());
    }
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

  private:
    // IDirectFrameConsumer (Section 5.2 single-consumer same-device zero-copy fast path):
    bool onDirectAttach(ID3D11Device* device, ID3D11DeviceContext* context,
                        const DisplayCaptureHubInfo& hubInfo, std::string& errorDetail) override;
    void onDirectDetach() noexcept override;
    bool onDirectFrame(ID3D11Texture2D* srcTex, const CapturedFrameMetaCopy& meta,
                       bool freshPicture, const CursorOverlay& cursor, bool cursorShapeChanged,
                       CursorShapeKind shapeKind, uint32_t shapeW, uint32_t shapeH,
                       uint32_t shapePitch, std::span<const uint8_t> shapeBytes) noexcept override;
    bool onDirectIdleTick() noexcept override;
    void onDirectBlocked(bool blocked) noexcept override;
    void onDirectFatal(int64_t code) noexcept override;
    bool promoteToSharedRing() override;

    bool startSharedRingPath(std::string& errorDetail);
    bool isSpecDirectEligible(const EncodePipelineStart& spec) const;
    bool canUseDirectFastPath() const;
    bool fulfillPendingDirectOrder() noexcept;

    bool initConverterAndEncoder(const EncodePipelineStart& spec, ID3D11Device* dev,
                                 ID3D11DeviceContext* ctx, std::string& errorDetail,
                                 int64_t& errorCode);
    void shutdownConverterAndEncoder() noexcept;
    bool openSharedRing(uint64_t& outGeneration, std::string& errorDetail) noexcept;
    void closeSharedRing() noexcept;
    bool initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh, uint32_t width,
                                  uint32_t height, bool p010, std::string& errorDetail,
                                  int64_t& errorCode);
    void shutdownCrossAdapter() noexcept;
    bool copyYuvAcrossAdapters() noexcept;
    bool openEncoder(const EncodePipelineStart& spec, ID3D11Device* capDev,
                     ID3D11DeviceContext* capCtx, bool useHdr10, std::string& errorDetail,
                     int64_t& errorCode);
    void syncEmbeddedCursorRegistration(bool wantEmbedded) noexcept;
    void encodeLoop();

    RealWinEncoderFactory defaultFactory_;
    IWinEncoderFactory* encoderFactory_ = nullptr;

    WinDisplayCaptureHub* hub_ = nullptr;
    EncodePipelineStart spec_{};
    IPictureSink* sink_ = nullptr;
    bool hasGpuPipeline_ = false;
    bool directMode_ = false;
    bool directHasConvertedFrame_ = false;
    bool directFresh_ = false;
    std::chrono::steady_clock::time_point directLastCapturedAt_{};
    bool registeredEmbeddedCursor_ = false;

    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device1> device1_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Fence> sharedFence_;
    std::array<ComPtr<ID3D11Texture2D>, CAPTURE_HUB_RING_SLOTS> openedTextures_{};
    uint64_t openedGeneration_ = 0ULL;

    // Cross-adapter transfer resources (Item 10: Level-2 secondary GPU offload).
    bool usingCrossAdapter_ = false;
    bool usingCrossSharedHandle_ = false;
    UniqueModule encodeD3D11Mod_;
    ComPtr<ID3D11Device> encodeDevice_;
    ComPtr<ID3D11DeviceContext> encodeContext_;
    ComPtr<ID3D11Texture2D> crossSharedSrc_;
    ComPtr<ID3D11Texture2D> crossSharedDst_;
    ComPtr<IDXGIKeyedMutex> crossSharedSrcMutex_;
    ComPtr<IDXGIKeyedMutex> crossSharedDstMutex_;
    UniqueHandle crossSharedHandle_;
    ComPtr<ID3D11Texture2D> crossStageRead_;
    ComPtr<ID3D11Texture2D> crossEncodeYuv_;

    D3D11Converter converter_;
    std::unique_ptr<IWinVideoEncoder> encoder_;
    std::unique_ptr<CursorShapeCopy> cursorShapeScratch_;

    UniqueHandle stopEvent_;
    UniqueHandle orderEvent_;
    UniqueHandle frameWakeEvent_;
    std::atomic<uint64_t> targetBps_{20'000'000ULL};
    std::atomic<bool> keyframeRequested_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::thread encodeThread_;
};

} // namespace satellite::screen::win

#endif
