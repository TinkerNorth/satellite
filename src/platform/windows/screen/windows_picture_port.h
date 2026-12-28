// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows IPicturePort implementation uniting SatelliteDisplay Protocol 1.2
// zero-copy GPU frame ring (WinVirtualDisplayPool + satdisplay::RingReader),
// signed 3rd-party VDDs, DXGI Desktop Duplication (with WGC fallback), GPU HLSL
// 8-bit NV12 / 10-bit P010 HDR10 colour/rotation/cursor conversion, all-GPU
// video encoding (NVENC, AMF, Intel oneVPL, Media Foundation HW/SW MFT),
// separate hardware cursor channel (0x07), and Layer 1-4 zero-black-screen
// topology safety.
#pragma once

#ifdef _WIN32

#include "core/screen/display_strategy_policy.h"
#include "core/screen/picture_port.h"
#include "core/screen/win_picture_policy.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/wgc_capture.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_video_encoder.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace satellite::screen::win {

// Returns true only when a converted desktop frame is ready to answer an order.
// Never poll sink_->takeOrder() before Frame 0 is held, or the initial Keyframe
// order would be consumed and discarded with no answer (Frame-0 deadlock).
constexpr bool canPollWinPictureOrder(bool hasConvertedFrame) noexcept { return hasConvertedFrame; }

class WindowsPicturePort final : public IPicturePort {
  public:
    explicit WindowsPicturePort(std::shared_ptr<WinVirtualDisplayPool> vdisplay = nullptr,
                                std::shared_ptr<WindowsDisplayTopologyPort> topology = nullptr);
    ~WindowsPicturePort() override;
    WindowsPicturePort(const WindowsPicturePort&) = delete;
    WindowsPicturePort& operator=(const WindowsPicturePort&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override;
    bool restorePhysicalDisplays() override;
    void setCursorSink(ICursorSink* sink) noexcept override {
        cursorSink_.store(sink, std::memory_order_release);
    }

  private:
    struct ProbeOutcome {
        WinDisplaySnapshot display;
        WinEncoderChoice choice;
        std::vector<WinEncoderProbeResult> probes;
        VirtualDisplayDriverInfo vddInfo;
        std::vector<DisplayDescriptor> displays;
        uint32_t windowsBuild = 0U;
    };

    ProbeOutcome probeSystem(std::string_view targetDisplayId = {});
    void startDisplayWatcher();
    void stopDisplayWatcher() noexcept;
    void watcherLoop();
    static LRESULT CALLBACK displayWatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                                  LPARAM lParam);
    void invokeChangeCallback();
    void requestChangeCallbackAsync() noexcept;
    void startControlWorker();
    void stopControlWorker() noexcept;
    void controlWorkerLoop();
    void pipelineLoop();
    bool initializePipelineOnThread(PictureStartResult& outRes);
    bool initSatdisplayRingAndEncodePipeline(const ProbeOutcome& probe,
                                             const VirtualDisplayHandleInfo& vinfo,
                                             PictureStartResult& outRes);
    bool initDxgiCaptureAndEncodePipeline(const ProbeOutcome& probe,
                                          std::string_view targetDisplayId,
                                          PictureStartResult& outRes);
    bool setupEncoderForChoice(const WinDisplaySnapshot& display, const WinEncoderChoice& choice,
                               const std::vector<WinEncoderProbeResult>& probes,
                               const PictureStart& what, bool useHdr10, std::string& errorDetail,
                               int64_t& errorCode);
    bool initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh, uint32_t width,
                                  uint32_t height, bool p010, std::string& errorDetail,
                                  int64_t& errorCode);
    bool copyYuvAcrossAdapters();
    void maybeApplyLayer1PhysicalBlanking(uint64_t virtualFramesDelivered, bool& blankAttempted);
    ID3D11Device* activeCaptureDevice() const noexcept;
    ID3D11DeviceContext* activeCaptureContext() const noexcept;
    void cleanupCaptureAndEncodeOnly() noexcept;
    void cleanupPipeline();
    bool sleepInterruptible(uint32_t ms) noexcept;

    std::shared_ptr<WinVirtualDisplayPool> vdisplay_;
    std::shared_ptr<WindowsDisplayTopologyPort> topology_;

    UniqueHandle orderEvent_;
    UniqueHandle startDoneEvent_;
    PictureStartResult startResult_{};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> preserveVirtualDisplayOnStop_{false};
    std::atomic<bool> physicalRestoreOverride_{false};
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    bool reconfigurePreserveVdisplay_ = false;
    std::thread pipelineThread_;

    // Pre-spawned cold control worker (ThreadRole::Background, 0 Hz idle via INFINITE wait)
    // that handles physical blanking and change notifications off ScreenPicture.
    UniqueHandle controlEvent_;
    std::atomic<bool> ctrlStop_{false};
    std::atomic<bool> ctrlBlankRequested_{false};
    std::atomic<bool> ctrlChangeNotifyRequested_{false};
    std::string ctrlVirtualDisplayId_;
    bool blankPhysicalSupported_ = false;
    std::thread controlThread_;

    mutable TrackedMutex changeCbMtx_{"win.picture.cb"};
    std::function<void()> changeCallback_;
    std::thread watcherThread_;
    std::atomic<DWORD> watcherThreadId_{0};
    std::atomic<bool> watcherStop_{false};
    UniqueHandle watcherReadyEvent_;

    // Pipeline state initialized, used, and torn down exclusively on pipelineThread_.
    IPictureSink* sink_ = nullptr;
    PictureStart activeStart_{};
    WinEncoderChoice activeChoice_{};
    DisplayStrategy activeStrategy_ = DisplayStrategy::PhysicalMirror;
    bool usingVirtualDisplay_ = false;
    bool usingSatdisplayRing_ = false;
    bool activeHdr10_ = false;
    VirtualDisplayHandle activeVirtualHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
    std::string activeVirtualDisplayId_;
    std::string activeCaptureTargetId_;
    uint32_t activeDisplayKey_ = 0U;
    uint32_t cursorSeq_ = 0U;

    std::unique_ptr<satdisplay::RingReader> satdisplayRing_;
    ComPtr<ID3D11Texture2D> ringCaptureTex_;

    bool usingWgc_ = false;
    bool usingCrossAdapter_ = false;
    bool usingCrossSharedHandle_ = false;
    DxgiCapture dxgi_;
    WgcCapture wgc_;
    UniqueModule fallbackD3D11Mod_;
    ComPtr<ID3D11Device> fallbackDevice_;
    ComPtr<ID3D11DeviceContext> fallbackContext_;
    D3D11Converter converter_;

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

    std::unique_ptr<IWinVideoEncoder> encoder_;
    std::atomic<bool> shadersVerified_{false};
};

} // namespace satellite::screen::win

#endif
