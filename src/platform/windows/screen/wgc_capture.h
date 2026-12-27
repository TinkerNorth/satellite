// SPDX-License-Identifier: LGPL-3.0-or-later

// Secondary Windows display capture fallback via Windows.Graphics.Capture (WinRT C ABI
// through runtimeobject.lib so both MSVC and MSYS2 MinGW-w64 compile without C++/WinRT).
// Activated automatically on hybrid-GPU or virtual displays where DXGI Desktop Duplication
// reports DXGI_ERROR_UNSUPPORTED.
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <d3d11.h>

#include <chrono>
#include <cstdint>
#include <string>

namespace satellite::screen::win {

struct WgcAcquiredFrame {
    bool hasFrame = false;
    bool fatal = false;
    std::chrono::steady_clock::time_point capturedAt{};
    ID3D11Texture2D* gpuTexture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t errorCode = 0;
};

class WgcCapture {
  public:
    WgcCapture() = default;
    ~WgcCapture() { shutdown(); }
    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    // Optional caller-owned Win32 event signaled immediately from WGC's
    // FrameArrived callback so capture never relies on polling sleeps.
    void setFrameArrivedEvent(HANDLE event) noexcept { frameArrivedEvent_ = event; }

    // Initializes a free-threaded WGC frame pool and capture session targeting `monitor`
    // on the supplied D3D11 device (zero CPU readback).
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context, HMONITOR monitor,
                    uint32_t width, uint32_t height, std::string& errorDetail, int64_t& errorCode);

    // Polls the free-threaded frame pool for the latest GPU frame and copies it into an
    // owned GPU-only surface before closing the capture frame.
    WgcAcquiredFrame acquire();

    ID3D11Texture2D* lastGpuTexture() const noexcept { return gpuCopyTex_.get(); }

    void shutdown() noexcept;

  private:
    bool ensureGpuCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc);

    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IUnknown> winrtDevice_;
    ComPtr<IUnknown> captureItem_;
    ComPtr<IUnknown> framePool_;
    ComPtr<IUnknown> session_;
    ComPtr<IUnknown> frameArrivedHandler_;
    INT64 frameArrivedToken_ = 0;
    bool frameArrivedRegistered_ = false;
    HANDLE frameArrivedEvent_ = nullptr;
    ComPtr<ID3D11Texture2D> gpuCopyTex_;
    D3D11_TEXTURE2D_DESC gpuCopyDesc_{};
    uint32_t poolWidth_ = 0;
    uint32_t poolHeight_ = 0;
    bool roInitialized_ = false;
};

} // namespace satellite::screen::win

#endif
