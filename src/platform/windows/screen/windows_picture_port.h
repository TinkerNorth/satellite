// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows IPicturePort implementation uniting DXGI Desktop Duplication (with WGC
// fallback), GPU HLSL colour/HDR->SDR/rotation/cursor conversion, and all-GPU video
// encoding (NVIDIA NVENC, AMD AMF, Intel oneVPL, Media Foundation Hardware MFT, and
// built-in Windows Software H.264 MFT fallback).
#pragma once

#ifdef _WIN32

#include "core/screen/picture_port.h"
#include "core/screen/win_picture_policy.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/wgc_capture.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

namespace satellite::screen::win {

// Returns true only when a converted desktop frame is ready to answer an order.
// Never poll sink_->takeOrder() before Frame 0 is held, or the initial Keyframe
// order would be consumed and discarded with no answer (Frame-0 deadlock).
constexpr bool canPollWinPictureOrder(bool hasConvertedFrame) noexcept { return hasConvertedFrame; }

class WindowsPicturePort final : public IPicturePort {
  public:
    WindowsPicturePort();
    ~WindowsPicturePort() override;
    WindowsPicturePort(const WindowsPicturePort&) = delete;
    WindowsPicturePort& operator=(const WindowsPicturePort&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override;

  private:
    struct ProbeOutcome {
        WinDisplaySnapshot display;
        WinEncoderChoice choice;
        std::vector<WinEncoderProbeResult> probes;
    };

    ProbeOutcome probeSystem();
    void startDisplayWatcher();
    void stopDisplayWatcher() noexcept;
    void watcherLoop();
    static LRESULT CALLBACK displayWatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                                  LPARAM lParam);
    void invokeChangeCallback();
    void pipelineLoop();
    bool initializePipelineOnThread(PictureStartResult& outRes);
    bool setupEncoderForChoice(const WinDisplaySnapshot& display, const WinEncoderChoice& choice,
                               const std::vector<WinEncoderProbeResult>& probes,
                               const PictureStart& what, std::string& errorDetail,
                               int64_t& errorCode);
    bool initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh, uint32_t width,
                                  uint32_t height, std::string& errorDetail, int64_t& errorCode);
    bool copyNv12AcrossAdapters();
    ID3D11Device* activeCaptureDevice() const noexcept;
    ID3D11DeviceContext* activeCaptureContext() const noexcept;
    void cleanupPipeline() noexcept;
    bool sleepInterruptible(uint32_t ms) noexcept;

    UniqueHandle orderEvent_;
    UniqueHandle startDoneEvent_;
    PictureStartResult startResult_{};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::thread pipelineThread_;

    mutable TrackedMutex changeCbMtx_{"win.picture.cb"};
    std::function<void()> changeCallback_;
    std::thread watcherThread_;
    std::atomic<DWORD> watcherThreadId_{0};
    UniqueHandle watcherReadyEvent_;

    // Pipeline state initialized, used, and torn down exclusively on pipelineThread_
    // so COM/WinRT apartments (CoInitializeEx / RoInitialize) remain symmetric.
    IPictureSink* sink_ = nullptr;
    PictureStart activeStart_{};
    WinEncoderChoice activeChoice_{};
    bool usingWgc_ = false;
    bool usingCrossAdapter_ = false;
    DxgiCapture dxgi_;
    WgcCapture wgc_;
    UniqueModule fallbackD3D11Mod_;
    ComPtr<ID3D11Device> fallbackDevice_;
    ComPtr<ID3D11DeviceContext> fallbackContext_;
    D3D11Converter converter_;

    UniqueModule encodeD3D11Mod_;
    ComPtr<ID3D11Device> encodeDevice_;
    ComPtr<ID3D11DeviceContext> encodeContext_;
    ComPtr<ID3D11Texture2D> crossStageRead_;
    ComPtr<ID3D11Texture2D> crossEncodeNv12_;

    std::unique_ptr<IWinVideoEncoder> encoder_;
    std::atomic<bool> shadersVerified_{false};
};

} // namespace satellite::screen::win

#endif
