// SPDX-License-Identifier: LGPL-3.0-or-later

// Primary Windows desktop capture via DXGI Desktop Duplication (IDXGIOutput5::DuplicateOutput1
// with IDXGIOutput1::DuplicateOutput fallback). Captures SDR BGRA8, HDR10 R10G10B10A2, and
// scRGB FP16 surfaces purely on the GPU with zero CPU readback, plus hardware cursor shape
// and position extraction.
#pragma once

#ifdef _WIN32

#include "core/screen/win_color_math.h"
#include "core/screen/win_picture_policy.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen::win {

struct WinDisplaySnapshot {
    bool hasDisplay = false;
    HMONITOR monitor = nullptr;
    std::string displayId;
    std::wstring gdiDeviceName;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    DisplayRotation rotation = DisplayRotation::Identity;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    bool hdr10Supported = false;
    Hdr10MasteringMetadata masteringMetadata{};
    float sdrWhiteNits = DEFAULT_SDR_WHITE_NITS;
    float peakNits = DEFAULT_HDR_PEAK_NITS;
    WinAdapterInfo displayAdapter;
    std::vector<WinAdapterInfo> allAdapters;
};

struct DxgiAcquiredFrame {
    DxgiEvent event = DxgiEvent::TimeoutNoUpdate;
    bool freshPicture = false;
    bool cursorShapeChanged = false;
    std::chrono::steady_clock::time_point capturedAt{};
    ID3D11Texture2D* gpuTexture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    DisplayRotation rotation = DisplayRotation::Identity;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    float sdrWhiteNits = DEFAULT_SDR_WHITE_NITS;
    float peakNits = DEFAULT_HDR_PEAK_NITS;
    CursorOverlay cursor;
    CursorShapeKind cursorShapeKind = CursorShapeKind::None;
    uint32_t cursorShapeWidth = 0;
    uint32_t cursorShapeHeight = 0;
    uint32_t cursorShapePitch = 0;
    std::span<const uint8_t> cursorShapeBytes;
    int64_t errorCode = 0;
};

// Enumerates all DXGI adapters and finds the requested display (`targetDisplayId`
// matching an opaque disp:<hash> ID or GDI device name), falling back to the primary
// active desktop display when empty or not found.
WinDisplaySnapshot probeDisplayById(std::string_view targetDisplayId,
                                    bool failIfTargetNotFound = false);
WinDisplaySnapshot probePrimaryDisplay();

// Creates a multithread-protected D3D11 hardware device on the adapter matching the given LUID.
// `outD3D11Mod` must outlive `outDevice` and `outContext` so d3d11.dll stays loaded until they
// are released.
bool createD3D11DeviceForAdapterLuid(uint32_t luidLow, int32_t luidHigh, UniqueModule& outD3D11Mod,
                                     ComPtr<ID3D11Device>& outDevice,
                                     ComPtr<ID3D11DeviceContext>& outContext,
                                     std::string& errorDetail, int64_t& errorCode);

class DxgiCapture {
  public:
    DxgiCapture() = default;
    ~DxgiCapture() { shutdown(); }
    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    // Creates the D3D11 device on the selected display's adapter and opens Desktop Duplication.
    // Empty `targetDisplayId` targets the primary display.
    bool initialize(std::string& errorDetail, int64_t& errorCode,
                    std::string_view targetDisplayId = {}, bool failIfTargetNotFound = false);

    // Blocks up to `timeoutMs` in AcquireNextFrame and copies any updated desktop texture to
    // the owned GPU-only surface before immediately releasing the duplication frame.
    DxgiAcquiredFrame acquire(uint32_t timeoutMs);

    bool reacquireDuplication(std::string& errorDetail, int64_t& errorCode);
    bool recreateDevice(std::string& errorDetail, int64_t& errorCode);

    ID3D11Device* device() const noexcept { return device_.get(); }
    ID3D11DeviceContext* context() const noexcept { return context_.get(); }
    ID3D11Texture2D* lastGpuTexture() const noexcept { return gpuCopyTex_.get(); }
    const WinDisplaySnapshot& display() const noexcept { return display_; }

    void shutdown() noexcept;

  private:
    bool openDuplication(std::string& errorDetail, int64_t& errorCode);
    bool ensureGpuCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc);

    UniqueModule dxgiMod_;
    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutput1> output1_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> gpuCopyTex_;
    D3D11_TEXTURE2D_DESC gpuCopyDesc_{};

    WinDisplaySnapshot display_;
    std::string targetDisplayId_;
    CursorOverlay cursor_;
    std::vector<uint8_t> pointerShapeBuf_;
    uint32_t pointerShapePitch_ = 0;
    uint32_t pointerShapeHeightRaw_ = 0;
    CaptureColorSpace activeColorSpace_ = CaptureColorSpace::SdrBgra8;
};

} // namespace satellite::screen::win

#endif
