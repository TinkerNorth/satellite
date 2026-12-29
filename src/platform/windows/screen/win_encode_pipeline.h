// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows per-profile IEncodePipeline: owns an isolated ID3D11Device5 +
// ID3D11DeviceContext4 + D3D11Converter + hardware/software encoder so N
// concurrent viewers (e.g. 4K120 HDR10 P010 + 1080p60 SDR NV12 tonemap)
// consume the same WinDisplayCaptureHub GPU textures in parallel with zero
// D3D11 context contention and zero CPU pixel copies.
#pragma once

#ifdef _WIN32

#include "core/screen/display_capture_hub.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <d3d11_4.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::win {

class WinEncodePipeline final : public IEncodePipeline {
  public:
    WinEncodePipeline() = default;
    ~WinEncodePipeline() override { stop(); }
    WinEncodePipeline(const WinEncodePipeline&) = delete;
    WinEncodePipeline& operator=(const WinEncodePipeline&) = delete;

    bool start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec, IPictureSink& sink,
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
    bool openSharedRing(uint64_t& outGeneration, std::string& errorDetail) noexcept;
    void closeSharedRing() noexcept;
    bool openEncoder(std::string& errorDetail, int64_t& errorCode);
    void encodeLoop();

    WinDisplayCaptureHub* hub_ = nullptr;
    EncodePipelineStart spec_{};
    IPictureSink* sink_ = nullptr;

    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device1> device1_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Fence> sharedFence_;
    std::array<ComPtr<ID3D11Texture2D>, CAPTURE_HUB_RING_SLOTS> openedTextures_{};
    uint64_t openedGeneration_ = 0ULL;

    D3D11Converter converter_;
    std::unique_ptr<IWinVideoEncoder> encoder_;
    std::vector<uint8_t> sanitizeScratch_;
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
