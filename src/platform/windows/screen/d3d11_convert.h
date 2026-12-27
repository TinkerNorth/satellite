// SPDX-License-Identifier: LGPL-3.0-or-later

// GPU colour-conversion, HDR10/scRGB tonemapping OR native 10-bit PQ BT.2020
// P010 output, display rotation, aspect-fit scaling, and hardware-cursor
// compositing pass writing directly into DXGI_FORMAT_NV12 (SDR) or
// DXGI_FORMAT_P010 (HDR10), with split R8/R8G8 or R16/R16G16 fallback planes
// when a software device lacks packed YUV RTVs.
#pragma once

#ifdef _WIN32

#include "core/screen/win_color_math.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <d3d11.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace satellite::screen::win {

struct CursorOverlay {
    bool visible = false;
    CursorShapeKind kind = CursorShapeKind::None;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct ConvertRequest {
    ID3D11Texture2D* sourceTexture = nullptr;
    uint32_t sourceWidth = 0;
    uint32_t sourceHeight = 0;
    DisplayRotation rotation = DisplayRotation::Identity;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    float sdrWhiteNits = DEFAULT_SDR_WHITE_NITS;
    float peakNits = DEFAULT_HDR_PEAK_NITS;
    CursorOverlay cursor;
};

class D3D11Converter {
  public:
    D3D11Converter() = default;
    ~D3D11Converter() { shutdown(); }
    D3D11Converter(const D3D11Converter&) = delete;
    D3D11Converter& operator=(const D3D11Converter&) = delete;

    // Compiles HLSL shaders via System32 d3dcompiler_47.dll and allocates the persistent
    // NV12 (8-bit SDR) or P010 (10-bit HDR10 PQ BT.2020) output surface (or split
    // R8/R8G8 / R16/R16G16 fallback surfaces if packed YUV RTVs are unsupported).
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t outWidth,
                    uint32_t outHeight, std::string& errorDetail, int64_t& errorCode,
                    bool hdr10P010Output = false);

    // Proves shader compilation alone (used by support() probe before a stream starts).
    static bool probeShaders(std::string& errorDetail, int64_t& errorCode);

    // Uploads a new DXGI pointer shape bitmap to the GPU cursor texture (only when changed).
    // For Monochrome shapes, `shapeBytes` is DXGI's 1bpp AND-then-XOR bitmap of height 2*h.
    bool updateCursorShape(CursorShapeKind kind, uint32_t width, uint32_t height, uint32_t pitch,
                           std::span<const uint8_t> shapeBytes);

    // Executes the Y and UV passes on the GPU with zero CPU readback.
    bool convert(const ConvertRequest& request);

    // Persistent NV12 (SDR) or P010 (HDR10) packed output texture (valid when usingNv12Target()).
    ID3D11Texture2D* nv12Texture() const noexcept { return nv12Tex_.get(); }
    ID3D11Texture2D* p010Texture() const noexcept { return hdr10P010_ ? nv12Tex_.get() : nullptr; }
    // Split fallback plane textures (R8/R8G8 for SDR, R16/R16G16 for P010).
    ID3D11Texture2D* splitYTexture() const noexcept { return splitYTex_.get(); }
    ID3D11Texture2D* splitUvTexture() const noexcept { return splitUvTex_.get(); }
    bool usingNv12Target() const noexcept { return usingNv12_; }
    bool isP010Output() const noexcept { return hdr10P010_; }

    uint32_t outputWidth() const noexcept { return outWidth_; }
    uint32_t outputHeight() const noexcept { return outHeight_; }

    void shutdown() noexcept;

  private:
    bool createOutputTargets(std::string& errorDetail, int64_t& errorCode);
    bool ensureSourceSrv(ID3D11Texture2D* sourceTexture);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> psY_;
    ComPtr<ID3D11PixelShader> psUv_;
    ComPtr<ID3D11PixelShader> psYP010_;
    ComPtr<ID3D11PixelShader> psUvP010_;
    ComPtr<ID3D11SamplerState> linearSampler_;
    ComPtr<ID3D11Buffer> constBuf_;

    ComPtr<ID3D11Texture2D> nv12Tex_;
    ComPtr<ID3D11Texture2D> splitYTex_;
    ComPtr<ID3D11Texture2D> splitUvTex_;
    ComPtr<ID3D11RenderTargetView> rtvY_;
    ComPtr<ID3D11RenderTargetView> rtvUv_;
    bool usingNv12_ = false;
    bool hdr10P010_ = false;

    ID3D11Texture2D* cachedSrcTex_ = nullptr;
    ComPtr<ID3D11ShaderResourceView> cachedSrcSrv_;

    ComPtr<ID3D11Texture2D> cursorTex_;
    ComPtr<ID3D11ShaderResourceView> cursorSrv_;
    uint32_t cursorTexW_ = 0;
    uint32_t cursorTexH_ = 0;
    std::vector<uint8_t> cursorScratch_;

    uint32_t outWidth_ = 0;
    uint32_t outHeight_ = 0;
};

} // namespace satellite::screen::win

#endif
