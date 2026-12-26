// SPDX-License-Identifier: LGPL-3.0-or-later

// GPU colour-conversion, HDR10/scRGB tonemapping, display rotation, aspect-fit scaling,
// and hardware-cursor compositing pass writing directly into a DXGI_FORMAT_NV12 surface
// (or split R8_UNORM + R8G8_UNORM fallback planes when a software device lacks NV12 RTVs).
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
    // NV12 output surface (or split R8/R8G8 fallback surfaces if NV12 RTV is unsupported).
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t outWidth,
                    uint32_t outHeight, std::string& errorDetail, int64_t& errorCode);

    // Proves shader compilation alone (used by support() probe before a stream starts).
    static bool probeShaders(std::string& errorDetail, int64_t& errorCode);

    // Uploads a new DXGI pointer shape bitmap to the GPU cursor texture (only when changed).
    // For Monochrome shapes, `shapeBytes` is DXGI's 1bpp AND-then-XOR bitmap of height 2*h.
    bool updateCursorShape(CursorShapeKind kind, uint32_t width, uint32_t height, uint32_t pitch,
                           std::span<const uint8_t> shapeBytes);

    // Executes the Y and UV passes on the GPU with zero CPU readback.
    bool convert(const ConvertRequest& request);

    // Persistent NV12 output texture (valid when usingNv12Target() is true).
    ID3D11Texture2D* nv12Texture() const noexcept { return nv12Tex_.get(); }
    // Split fallback plane textures (valid when usingNv12Target() is false).
    ID3D11Texture2D* splitYTexture() const noexcept { return splitYTex_.get(); }
    ID3D11Texture2D* splitUvTexture() const noexcept { return splitUvTex_.get(); }
    bool usingNv12Target() const noexcept { return usingNv12_; }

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
    ComPtr<ID3D11SamplerState> linearSampler_;
    ComPtr<ID3D11Buffer> constBuf_;

    ComPtr<ID3D11Texture2D> nv12Tex_;
    ComPtr<ID3D11Texture2D> splitYTex_;
    ComPtr<ID3D11Texture2D> splitUvTex_;
    ComPtr<ID3D11RenderTargetView> rtvY_;
    ComPtr<ID3D11RenderTargetView> rtvUv_;
    bool usingNv12_ = false;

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
