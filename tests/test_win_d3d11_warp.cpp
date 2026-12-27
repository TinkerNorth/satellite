// SPDX-License-Identifier: LGPL-3.0-or-later

// Real D3D11 WARP software-adapter GPU render & built-in software H.264 MFT verification
// test. Runs on GitHub Actions windows-2022 runners (and any Windows PC) with no physical
// GPU required, verifying the production HLSL colour/HDR->SDR/rotation/aspect-fit/cursor
// shaders against the pure CPU reference math within 1 rounding step and checking
// Media Foundation software H.264 bitstream ordering, zero filler, and Again/BEHIND rules.

#ifdef _WIN32

#include "core/screen/picture_link.h"
#include "core/screen/stream_headers.h"
#include "core/screen/win_color_math.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/mft_encoder.h"
#include "platform/windows/screen/windows_picture_port.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "test_util.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::win;

namespace {

using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                             const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

uint16_t floatToHalf(float value) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16U) & 0x8000U;
    const int32_t exp = static_cast<int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
    const uint32_t frac = bits & 0x007FFFFFU;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00U);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10U) | (frac >> 13U));
}

uint32_t packR10G10B10A2(float r, float g, float b) noexcept {
    const auto q = [](float v) -> uint32_t {
        const float c = std::clamp(v, 0.0f, 1.0f);
        return static_cast<uint32_t>(std::lround(c * 1023.0f)) & 0x3FFU;
    };
    return q(r) | (q(g) << 10U) | (q(b) << 20U) | (3U << 30U);
}

bool createWarpDevice(UniqueModule& d3d11Mod, ComPtr<ID3D11Device>& dev,
                      ComPtr<ID3D11DeviceContext>& ctx) {
    d3d11Mod = loadSystem32Dll(L"d3d11.dll");
    if (!d3d11Mod) return false;
    auto* createFn = procAddress<D3D11CreateDeviceFn>(d3d11Mod.get(), "D3D11CreateDevice");
    if (createFn == nullptr) return false;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = createFn(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0U, levels, 2U,
                                D3D11_SDK_VERSION, dev.put(), &chosen, ctx.put());
    return SUCCEEDED(hr) && dev && ctx;
}

bool readbackNv12(ID3D11Device* dev, ID3D11DeviceContext* ctx, const D3D11Converter& conv,
                  std::vector<uint8_t>& outY, std::vector<uint8_t>& outUv) {
    const uint32_t w = conv.outputWidth();
    const uint32_t h = conv.outputHeight();
    outY.assign(static_cast<size_t>(w) * h, 0U);
    outUv.assign(static_cast<size_t>(w) * (h / 2U), 0U);

    if (conv.usingNv12Target() && conv.nv12Texture() != nullptr) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stage;
        if (FAILED(dev->CreateTexture2D(&desc, nullptr, stage.put()))) return false;
        ctx->CopyResource(stage.get(), conv.nv12Texture());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(stage.get(), 0, D3D11_MAP_READ, 0, &map))) return false;
        const auto* src = static_cast<const uint8_t*>(map.pData);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(outY.data() + static_cast<size_t>(y) * w,
                        src + static_cast<size_t>(y) * map.RowPitch, w);
        }
        const uint8_t* srcUv = src + static_cast<size_t>(h) * map.RowPitch;
        for (uint32_t y = 0; y < h / 2U; ++y) {
            std::memcpy(outUv.data() + static_cast<size_t>(y) * w,
                        srcUv + static_cast<size_t>(y) * map.RowPitch, w);
        }
        ctx->Unmap(stage.get(), 0);
        return true;
    }

    if (conv.splitYTexture() != nullptr && conv.splitUvTexture() != nullptr) {
        D3D11_TEXTURE2D_DESC yDesc{};
        yDesc.Width = w;
        yDesc.Height = h;
        yDesc.MipLevels = 1;
        yDesc.ArraySize = 1;
        yDesc.Format = DXGI_FORMAT_R8_UNORM;
        yDesc.SampleDesc.Count = 1;
        yDesc.Usage = D3D11_USAGE_STAGING;
        yDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stageY;
        if (FAILED(dev->CreateTexture2D(&yDesc, nullptr, stageY.put()))) return false;
        ctx->CopyResource(stageY.get(), conv.splitYTexture());
        D3D11_MAPPED_SUBRESOURCE mapY{};
        if (FAILED(ctx->Map(stageY.get(), 0, D3D11_MAP_READ, 0, &mapY))) return false;
        const auto* srcY = static_cast<const uint8_t*>(mapY.pData);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(outY.data() + static_cast<size_t>(y) * w,
                        srcY + static_cast<size_t>(y) * mapY.RowPitch, w);
        }
        ctx->Unmap(stageY.get(), 0);

        D3D11_TEXTURE2D_DESC uvDesc = yDesc;
        uvDesc.Width = w / 2U;
        uvDesc.Height = h / 2U;
        uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
        ComPtr<ID3D11Texture2D> stageUv;
        if (FAILED(dev->CreateTexture2D(&uvDesc, nullptr, stageUv.put()))) return false;
        ctx->CopyResource(stageUv.get(), conv.splitUvTexture());
        D3D11_MAPPED_SUBRESOURCE mapUv{};
        if (FAILED(ctx->Map(stageUv.get(), 0, D3D11_MAP_READ, 0, &mapUv))) return false;
        const auto* srcUv = static_cast<const uint8_t*>(mapUv.pData);
        for (uint32_t y = 0; y < h / 2U; ++y) {
            std::memcpy(outUv.data() + static_cast<size_t>(y) * w,
                        srcUv + static_cast<size_t>(y) * mapUv.RowPitch, w);
        }
        ctx->Unmap(stageUv.get(), 0);
        return true;
    }

    return false;
}

bool readbackP010(ID3D11Device* dev, ID3D11DeviceContext* ctx, const D3D11Converter& conv,
                  std::vector<uint16_t>& outY, std::vector<uint16_t>& outUv) {
    const uint32_t w = conv.outputWidth();
    const uint32_t h = conv.outputHeight();
    outY.assign(static_cast<size_t>(w) * h, 0U);
    outUv.assign(static_cast<size_t>(w) * (h / 2U), 0U);

    if (conv.usingNv12Target() && conv.p010Texture() != nullptr) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_P010;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stage;
        if (FAILED(dev->CreateTexture2D(&desc, nullptr, stage.put()))) return false;
        ctx->CopyResource(stage.get(), conv.p010Texture());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(stage.get(), 0, D3D11_MAP_READ, 0, &map))) return false;
        const auto* src = static_cast<const uint8_t*>(map.pData);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(outY.data() + static_cast<size_t>(y) * w,
                        src + static_cast<size_t>(y) * map.RowPitch, static_cast<size_t>(w) * 2U);
        }
        const uint8_t* srcUv = src + static_cast<size_t>(h) * map.RowPitch;
        for (uint32_t y = 0; y < h / 2U; ++y) {
            std::memcpy(outUv.data() + static_cast<size_t>(y) * w,
                        srcUv + static_cast<size_t>(y) * map.RowPitch, static_cast<size_t>(w) * 2U);
        }
        ctx->Unmap(stage.get(), 0);
        return true;
    }

    if (conv.splitYTexture() != nullptr && conv.splitUvTexture() != nullptr) {
        D3D11_TEXTURE2D_DESC yDesc{};
        yDesc.Width = w;
        yDesc.Height = h;
        yDesc.MipLevels = 1;
        yDesc.ArraySize = 1;
        yDesc.Format = DXGI_FORMAT_R16_UNORM;
        yDesc.SampleDesc.Count = 1;
        yDesc.Usage = D3D11_USAGE_STAGING;
        yDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stageY;
        if (FAILED(dev->CreateTexture2D(&yDesc, nullptr, stageY.put()))) return false;
        ctx->CopyResource(stageY.get(), conv.splitYTexture());
        D3D11_MAPPED_SUBRESOURCE mapY{};
        if (FAILED(ctx->Map(stageY.get(), 0, D3D11_MAP_READ, 0, &mapY))) return false;
        const auto* srcY = static_cast<const uint8_t*>(mapY.pData);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(outY.data() + static_cast<size_t>(y) * w,
                        srcY + static_cast<size_t>(y) * mapY.RowPitch, static_cast<size_t>(w) * 2U);
        }
        ctx->Unmap(stageY.get(), 0);

        D3D11_TEXTURE2D_DESC uvDesc = yDesc;
        uvDesc.Width = w / 2U;
        uvDesc.Height = h / 2U;
        uvDesc.Format = DXGI_FORMAT_R16G16_UNORM;
        ComPtr<ID3D11Texture2D> stageUv;
        if (FAILED(dev->CreateTexture2D(&uvDesc, nullptr, stageUv.put()))) return false;
        ctx->CopyResource(stageUv.get(), conv.splitUvTexture());
        D3D11_MAPPED_SUBRESOURCE mapUv{};
        if (FAILED(ctx->Map(stageUv.get(), 0, D3D11_MAP_READ, 0, &mapUv))) return false;
        const auto* srcUv = static_cast<const uint8_t*>(mapUv.pData);
        for (uint32_t y = 0; y < h / 2U; ++y) {
            std::memcpy(outUv.data() + static_cast<size_t>(y) * w,
                        srcUv + static_cast<size_t>(y) * mapUv.RowPitch,
                        static_cast<size_t>(w) * 2U);
        }
        ctx->Unmap(stageUv.get(), 0);
        return true;
    }

    return false;
}

ComPtr<ID3D11Texture2D> makeTexture(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                    const void* initData, uint32_t rowPitch) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA srd{};
    srd.pSysMem = initData;
    srd.SysMemPitch = rowPitch;
    ComPtr<ID3D11Texture2D> tex;
    const HRESULT hr = dev->CreateTexture2D(&desc, &srd, tex.put());
    if (FAILED(hr)) return {};
    return tex;
}

bool containsH264Filler(std::span<const uint8_t> annexB) noexcept {
    for (size_t i = 0; i + 4U < annexB.size(); ++i) {
        if (annexB[i] == 0x00U && annexB[i + 1U] == 0x00U) {
            size_t headerIdx = 0;
            if (annexB[i + 2U] == 0x01U) {
                headerIdx = i + 3U;
            } else if (annexB[i + 2U] == 0x00U && annexB[i + 3U] == 0x01U) {
                headerIdx = i + 4U;
            }
            if (headerIdx > 0U && headerIdx < annexB.size()) {
                if ((annexB[headerIdx] & 0x1FU) == 12U) return true;
            }
        }
    }
    return false;
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_d3d11_warp", []() {
        UniqueModule d3d11Mod;
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;

        TEST("WARP D3D11 device creation via System32 d3d11.dll");
        const bool warpOk = createWarpDevice(d3d11Mod, dev, ctx);
        EXPECT(warpOk);
        if (!warpOk) return;

        TEST("D3D11Converter HLSL shader compile via System32 d3dcompiler_47.dll");
        std::string errDetail;
        int64_t errCode = 0;
        EXPECT(D3D11Converter::probeShaders(errDetail, errCode));

        D3D11Converter conv;
        constexpr uint32_t W = 64;
        constexpr uint32_t H = 64;
        const bool initOk = conv.initialize(dev.get(), ctx.get(), W, H, errDetail, errCode);
        EXPECT(initOk);
        if (!initOk) {
            std::cout << "  D3D11Converter::initialize failed: " << errDetail << "\n";
            return;
        }
        std::cout << "  WARP output mode: "
                  << (conv.usingNv12Target()
                          ? "direct DXGI_FORMAT_NV12 RTV"
                          : "split R8_UNORM + R8G8_UNORM fallback (WARP lacks NV12 RTV)")
                  << "\n";

        // 1. SDR BGRA8 canonical colour accuracy against pure CPU BT.709 reference.
        TEST("WARP SDR BGRA8 conversion matches CPU BT.709 limited-range math within +/-1");
        {
            constexpr uint8_t SWATCHES[8][3] = {
                {0, 0, 0},   {255, 255, 255}, {255, 0, 0},   {0, 255, 0},
                {0, 0, 255}, {0, 255, 255},   {255, 0, 255}, {128, 128, 128},
            };
            std::vector<uint8_t> bgra(static_cast<size_t>(W) * H * 4U, 0U);
            std::vector<uint8_t> refRgb24(static_cast<size_t>(W) * H * 3U, 0U);
            for (uint32_t y = 0; y < H; ++y) {
                const uint32_t band = (y * 8U) / H;
                const uint8_t r = SWATCHES[band][0];
                const uint8_t g = SWATCHES[band][1];
                const uint8_t b = SWATCHES[band][2];
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t idx = static_cast<size_t>(y) * W + x;
                    bgra[idx * 4U + 0U] = b;
                    bgra[idx * 4U + 1U] = g;
                    bgra[idx * 4U + 2U] = r;
                    bgra[idx * 4U + 3U] = 255U;
                    refRgb24[idx * 3U + 0U] = r;
                    refRgb24[idx * 3U + 1U] = g;
                    refRgb24[idx * 3U + 2U] = b;
                }
            }
            auto tex =
                makeTexture(dev.get(), W, H, DXGI_FORMAT_B8G8R8A8_UNORM, bgra.data(), W * 4U);
            EXPECT(static_cast<bool>(tex));
            ConvertRequest req;
            req.sourceTexture = tex.get();
            req.sourceWidth = W;
            req.sourceHeight = H;
            req.colorSpace = CaptureColorSpace::SdrBgra8;
            EXPECT(conv.convert(req));

            std::vector<uint8_t> gpuY;
            std::vector<uint8_t> gpuUv;
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));

            std::vector<uint8_t> cpuY;
            std::vector<uint8_t> cpuUv;
            convertRgb8ToNv12Reference(refRgb24, W, H, cpuY, cpuUv);
            // Ignore the 1-row transition boundaries between bands where linear filtering blends.
            int maxDiffY = 0;
            int maxDiffUv = 0;
            for (uint32_t y = 0; y < H; ++y) {
                if ((y % 8U) == 0U || (y % 8U) == 7U) continue;
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t idx = static_cast<size_t>(y) * W + x;
                    maxDiffY = std::max(maxDiffY, std::abs(static_cast<int>(gpuY[idx]) -
                                                           static_cast<int>(cpuY[idx])));
                }
            }
            for (uint32_t cy = 0; cy < H / 2U; ++cy) {
                if ((cy % 4U) == 0U || (cy % 4U) == 3U) continue;
                for (uint32_t cx = 0; cx < W; ++cx) {
                    const size_t idx = static_cast<size_t>(cy) * W + cx;
                    maxDiffUv = std::max(maxDiffUv, std::abs(static_cast<int>(gpuUv[idx]) -
                                                             static_cast<int>(cpuUv[idx])));
                }
            }
            EXPECT(maxDiffY <= 1);
            EXPECT(maxDiffUv <= 1);
        }

        // 2. All 4 display rotations (0, 90, 180, 270) move coloured quadrants accurately.
        TEST("WARP display rotations 0/90/180/270 map quadrants accurately");
        {
            // Four distinct-luma quadrants: TL=white(235), TR=red(63), BL=green(173), BR=black(16).
            std::vector<uint8_t> bgra(static_cast<size_t>(W) * H * 4U, 0U);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t r = 0;
                    uint8_t g = 0;
                    uint8_t b = 0;
                    if (y < H / 2U && x < W / 2U) {
                        r = g = b = 255U;
                    } else if (y < H / 2U) {
                        r = 255U;
                    } else if (x < W / 2U) {
                        g = 255U;
                    }
                    const size_t idx = (static_cast<size_t>(y) * W + x) * 4U;
                    bgra[idx + 0U] = b;
                    bgra[idx + 1U] = g;
                    bgra[idx + 2U] = r;
                    bgra[idx + 3U] = 255U;
                }
            }
            auto tex =
                makeTexture(dev.get(), W, H, DXGI_FORMAT_B8G8R8A8_UNORM, bgra.data(), W * 4U);
            const DisplayRotation rots[4] = {DisplayRotation::Identity, DisplayRotation::Rotate90,
                                             DisplayRotation::Rotate180,
                                             DisplayRotation::Rotate270};
            for (DisplayRotation rot : rots) {
                ConvertRequest req;
                req.sourceTexture = tex.get();
                req.sourceWidth = W;
                req.sourceHeight = H;
                req.rotation = rot;
                EXPECT(conv.convert(req));
                std::vector<uint8_t> gpuY;
                std::vector<uint8_t> gpuUv;
                EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));

                // Check centre of top-left output quadrant (16, 16) against pure rotation math.
                const UvCoord srcUv = mapDesktopToSourceUv((16.5f / static_cast<float>(W)),
                                                           (16.5f / static_cast<float>(H)), rot);
                const auto sx = static_cast<uint32_t>(srcUv.u * static_cast<float>(W));
                const auto sy = static_cast<uint32_t>(srcUv.v * static_cast<float>(H));
                const size_t sIdx = (static_cast<size_t>(sy) * W + sx) * 4U;
                const Yuv8 expected =
                    rgbToBt709Limited({static_cast<float>(bgra[sIdx + 2U]) / 255.0f,
                                       static_cast<float>(bgra[sIdx + 1U]) / 255.0f,
                                       static_cast<float>(bgra[sIdx + 0U]) / 255.0f});
                const uint8_t actualY = gpuY[static_cast<size_t>(16U) * W + 16U];
                EXPECT(std::abs(static_cast<int>(actualY) - static_cast<int>(expected.y)) <= 1);
            }
        }

        // 3. Aspect-fit letterboxing produces exact BT.709 limited black bars (Y=16, U=128, V=128).
        TEST("WARP aspect-fit letterboxing writes limited-range black bars");
        {
            constexpr uint32_t SRC_W = 64;
            constexpr uint32_t SRC_H = 32;
            std::vector<uint8_t> white(static_cast<size_t>(SRC_W) * SRC_H * 4U, 255U);
            auto tex = makeTexture(dev.get(), SRC_W, SRC_H, DXGI_FORMAT_B8G8R8A8_UNORM,
                                   white.data(), SRC_W * 4U);
            ConvertRequest req;
            req.sourceTexture = tex.get();
            req.sourceWidth = SRC_W;
            req.sourceHeight = SRC_H;
            EXPECT(conv.convert(req));

            std::vector<uint8_t> gpuY;
            std::vector<uint8_t> gpuUv;
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));

            // Top bar (row 4) must be black (16, 128, 128); centre (row 32) must be white (235,
            // 128, 128).
            EXPECT_EQ(gpuY[static_cast<size_t>(4U) * W + 32U], uint8_t{16});
            EXPECT_EQ(gpuUv[static_cast<size_t>(2U) * W + 32U], uint8_t{128});
            EXPECT_EQ(gpuUv[static_cast<size_t>(2U) * W + 33U], uint8_t{128});
            EXPECT_EQ(gpuY[static_cast<size_t>(32U) * W + 32U], uint8_t{235});
        }

        // 4. All 3 DXGI cursor shapes (Color, MaskedColor, Monochrome).
        TEST(
            "WARP GPU cursor compositing matches CPU reference for Color, MaskedColor, Monochrome");
        {
            std::vector<uint8_t> bg(static_cast<size_t>(W) * H * 4U, 0U);
            for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) {
                bg[i * 4U + 0U] = 100U;
                bg[i * 4U + 1U] = 100U;
                bg[i * 4U + 2U] = 100U;
                bg[i * 4U + 3U] = 255U;
            }
            auto bgTex =
                makeTexture(dev.get(), W, H, DXGI_FORMAT_B8G8R8A8_UNORM, bg.data(), W * 4U);

            const auto rgb8ToY = [](std::array<uint8_t, 3> c) {
                return rgbToBt709Limited({static_cast<float>(c[0]) / 255.0f,
                                          static_cast<float>(c[1]) / 255.0f,
                                          static_cast<float>(c[2]) / 255.0f})
                    .y;
            };

            // 4a. Color cursor (4x4 red alpha=128)
            std::vector<uint8_t> colorShape(size_t{4} * 4U * 4U, 0U);
            for (size_t i = 0; i < 16U; ++i) {
                colorShape[i * 4U + 2U] = 255U;
                colorShape[i * 4U + 3U] = 128U;
            }
            EXPECT(conv.updateCursorShape(CursorShapeKind::Color, 4U, 4U, 16U, colorShape));
            ConvertRequest req;
            req.sourceTexture = bgTex.get();
            req.sourceWidth = W;
            req.sourceHeight = H;
            req.cursor = {true, CursorShapeKind::Color, 20, 20, 4U, 4U};
            EXPECT(conv.convert(req));
            std::vector<uint8_t> gpuY;
            std::vector<uint8_t> gpuUv;
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));
            const auto expectedColor = blendCursorPixel({100U, 100U, 100U}, CursorShapeKind::Color,
                                                        {0U, 0U, 255U, 128U}, 0U, 0U);
            EXPECT(std::abs(static_cast<int>(gpuY[static_cast<size_t>(21U) * W + 21U]) -
                            static_cast<int>(rgb8ToY(expectedColor))) <= 1);

            // 4b. MaskedColor cursor (alpha=0xFF XOR with 0xFF -> inverts 100 to 155)
            std::vector<uint8_t> maskedShape(size_t{4} * 4U * 4U, 255U);
            EXPECT(conv.updateCursorShape(CursorShapeKind::MaskedColor, 4U, 4U, 16U, maskedShape));
            req.cursor.kind = CursorShapeKind::MaskedColor;
            EXPECT(conv.convert(req));
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));
            const auto expectedMasked = blendCursorPixel(
                {100U, 100U, 100U}, CursorShapeKind::MaskedColor, {255U, 255U, 255U, 255U}, 0U, 0U);
            EXPECT(std::abs(static_cast<int>(gpuY[static_cast<size_t>(21U) * W + 21U]) -
                            static_cast<int>(rgb8ToY(expectedMasked))) <= 1);

            // 4c. Monochrome cursor (AND=1, XOR=1 -> invert; DXGI passes height = 2 * logicalH = 8)
            std::vector<uint8_t> monoShape(8U, 0xFFU);
            EXPECT(conv.updateCursorShape(CursorShapeKind::Monochrome, 4U, 8U, 1U, monoShape));
            req.cursor.kind = CursorShapeKind::Monochrome;
            EXPECT(conv.convert(req));
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));
            const auto expectedMono =
                blendCursorPixel({100U, 100U, 100U}, CursorShapeKind::Monochrome, {}, 0xFFU, 0xFFU);
            EXPECT(std::abs(static_cast<int>(gpuY[static_cast<size_t>(21U) * W + 21U]) -
                            static_cast<int>(rgb8ToY(expectedMono))) <= 1);

            // Short pitch validation (M2): reject color pitch < width*4 and mono pitch < ceil(w/8).
            std::vector<uint8_t> badPitchBuf(64U, 0U);
            EXPECT(!conv.updateCursorShape(CursorShapeKind::Color, 4U, 4U, 8U, badPitchBuf));
            EXPECT(!conv.updateCursorShape(CursorShapeKind::MaskedColor, 4U, 4U, 12U, badPitchBuf));
            EXPECT(!conv.updateCursorShape(CursorShapeKind::Monochrome, 16U, 8U, 1U, badPitchBuf));

            // Frame-0 order gate (C1): never poll sink before first converted frame exists.
            EXPECT(!canPollWinPictureOrder(false));
            EXPECT(canPollWinPictureOrder(true));
            PictureOrders orders;
            PictureOrder kfOrder;
            kfOrder.kind = PictureOrderKind::Keyframe;
            kfOrder.frame = 1U;
            EXPECT(orders.offer(kfOrder));
            EXPECT(!canPollWinPictureOrder(false));
            EXPECT(!orders.out());
            const auto gotKf = canPollWinPictureOrder(true) ? orders.take(true) : std::nullopt;
            EXPECT(gotKf.has_value() && gotKf->kind == PictureOrderKind::Keyframe);
        }

        // 5. HDR10 (R10G10B10A2_UNORM) & scRGB (R16G16B16A16_FLOAT) tonemap accuracy.
        TEST("WARP HDR10 PQ BT.2020 and scRGB FP16 tonemapping match CPU reference within +/-1");
        {
            // HDR10: PQ value 0.5807 (~203 nits SDR white)
            const uint32_t pqWhite = packR10G10B10A2(0.5807f, 0.5807f, 0.5807f);
            std::vector<uint32_t> hdrPixels(static_cast<size_t>(W) * H, pqWhite);
            auto hdrTex = makeTexture(dev.get(), W, H, DXGI_FORMAT_R10G10B10A2_UNORM,
                                      hdrPixels.data(), W * 4U);
            ConvertRequest req;
            req.sourceTexture = hdrTex.get();
            req.sourceWidth = W;
            req.sourceHeight = H;
            req.colorSpace = CaptureColorSpace::Hdr10PqBt2020;
            req.sdrWhiteNits = 203.0f;
            req.peakNits = 1000.0f;
            EXPECT(conv.convert(req));

            std::vector<uint8_t> gpuY;
            std::vector<uint8_t> gpuUv;
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));
            const float qPq = static_cast<float>(std::lround(0.5807f * 1023.0f)) / 1023.0f;
            const Yuv8 expectedHdr =
                rgbToBt709Limited(hdr10PqToSdr({qPq, qPq, qPq}, 203.0f, 1000.0f));
            EXPECT(std::abs(static_cast<int>(gpuY[static_cast<size_t>(32U) * W + 32U]) -
                            static_cast<int>(expectedHdr.y)) <= 1);

            // scRGB FP16: 1.0 = 80 nits, so 2.5 = 200 nits
            const uint16_t h25 = floatToHalf(2.5f);
            const uint16_t h1 = floatToHalf(1.0f);
            std::vector<uint16_t> scPixels(static_cast<size_t>(W) * H * 4U);
            for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) {
                scPixels[i * 4U + 0U] = h25;
                scPixels[i * 4U + 1U] = h25;
                scPixels[i * 4U + 2U] = h25;
                scPixels[i * 4U + 3U] = h1;
            }
            auto scTex = makeTexture(dev.get(), W, H, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                     scPixels.data(), W * 8U);
            req.sourceTexture = scTex.get();
            req.colorSpace = CaptureColorSpace::ScRgbLinearFp16;
            EXPECT(conv.convert(req));
            EXPECT(readbackNv12(dev.get(), ctx.get(), conv, gpuY, gpuUv));
            const Yuv8 expectedSc =
                rgbToBt709Limited(scRgbToSdr({2.5f, 2.5f, 2.5f}, 203.0f, 1000.0f));
            EXPECT(std::abs(static_cast<int>(gpuY[static_cast<size_t>(32U) * W + 32U]) -
                            static_cast<int>(expectedSc.y)) <= 1);
        }

        // 5b. 10-bit P010 HDR10 BT.2020 PQ shader accuracy against pure CPU reference.
        TEST("WARP 10-bit P010 HDR10 PQ BT.2020 and scRGB shaders match CPU reference within +/-2");
        {
            D3D11Converter p010Conv;
            const bool p010Ok =
                p010Conv.initialize(dev.get(), ctx.get(), W, H, errDetail, errCode, true);
            EXPECT(p010Ok);
            if (p010Ok) {
                EXPECT(p010Conv.isP010Output());

                // HDR10 R10G10B10A2 PQ input -> P010 limited BT.2020.
                const uint32_t pqRed = packR10G10B10A2(0.7518f, 0.2500f, 0.1250f);
                std::vector<uint32_t> pqPixels(static_cast<size_t>(W) * H, pqRed);
                auto pqTex = makeTexture(dev.get(), W, H, DXGI_FORMAT_R10G10B10A2_UNORM,
                                         pqPixels.data(), W * 4U);
                ConvertRequest req;
                req.sourceTexture = pqTex.get();
                req.sourceWidth = W;
                req.sourceHeight = H;
                req.colorSpace = CaptureColorSpace::Hdr10PqBt2020;
                EXPECT(p010Conv.convert(req));

                std::vector<uint16_t> gpuY;
                std::vector<uint16_t> gpuUv;
                EXPECT(readbackP010(dev.get(), ctx.get(), p010Conv, gpuY, gpuUv));

                const float qr = static_cast<float>(std::lround(0.7518f * 1023.0f)) / 1023.0f;
                const float qg = static_cast<float>(std::lround(0.2500f * 1023.0f)) / 1023.0f;
                const float qb = static_cast<float>(std::lround(0.1250f * 1023.0f)) / 1023.0f;
                const Yuv10 expectedPq = rgbToBt2020PqLimited10({qr, qg, qb});
                const auto gotY10 = static_cast<uint16_t>(
                    static_cast<unsigned>(gpuY[static_cast<size_t>(32U) * W + 32U]) >> 6U);
                const auto gotU10 = static_cast<uint16_t>(
                    static_cast<unsigned>(gpuUv[static_cast<size_t>(16U) * W + 32U]) >> 6U);
                const auto gotV10 = static_cast<uint16_t>(
                    static_cast<unsigned>(gpuUv[static_cast<size_t>(16U) * W + 33U]) >> 6U);
                EXPECT(std::abs(static_cast<int>(gotY10) - static_cast<int>(expectedPq.y)) <= 2);
                EXPECT(std::abs(static_cast<int>(gotU10) - static_cast<int>(expectedPq.u)) <= 2);
                EXPECT(std::abs(static_cast<int>(gotV10) - static_cast<int>(expectedPq.v)) <= 2);

                // scRGB FP16 (2.5 -> 200 nits) -> P010 BT.2020 PQ.
                const uint16_t h25 = floatToHalf(2.5f);
                const uint16_t h1 = floatToHalf(1.0f);
                std::vector<uint16_t> scPixels(static_cast<size_t>(W) * H * 4U);
                for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) {
                    scPixels[i * 4U + 0U] = h25;
                    scPixels[i * 4U + 1U] = h25;
                    scPixels[i * 4U + 2U] = h25;
                    scPixels[i * 4U + 3U] = h1;
                }
                auto scTex = makeTexture(dev.get(), W, H, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                         scPixels.data(), W * 8U);
                req.sourceTexture = scTex.get();
                req.colorSpace = CaptureColorSpace::ScRgbLinearFp16;
                EXPECT(p010Conv.convert(req));
                EXPECT(readbackP010(dev.get(), ctx.get(), p010Conv, gpuY, gpuUv));

                const Yuv10 expectedSc10 = scRgbToBt2020PqLimited10({2.5f, 2.5f, 2.5f});
                const auto gotScY10 = static_cast<uint16_t>(
                    static_cast<unsigned>(gpuY[static_cast<size_t>(32U) * W + 32U]) >> 6U);
                EXPECT(std::abs(static_cast<int>(gotScY10) - static_cast<int>(expectedSc10.y)) <=
                       2);
                p010Conv.shutdown();
            }
        }

        // 6. Real built-in Media Foundation Software H.264 MFT encode on WARP NV12 output.
        TEST("Built-in Windows Software H.264 MFT encodes WARP frames with SaysNone and no filler");
        {
            const WinEncoderProbeResult swProbe = probeMftSoftwareEncoder();
            if (swProbe.status != WinProbeStatus::Ready) {
                std::cout << "  [SKIP] Software H.264 MFT unavailable on this Windows image: "
                          << swProbe.detail << " (code=" << swProbe.code << ")\n";
            } else {
                D3D11Converter encConv;
                constexpr uint32_t EW = 320;
                constexpr uint32_t EH = 180;
                EXPECT(encConv.initialize(dev.get(), ctx.get(), EW, EH, errDetail, errCode));
                std::vector<uint8_t> frame(static_cast<size_t>(EW) * EH * 4U, 0U);
                for (uint32_t y = 0; y < EH; ++y) {
                    for (uint32_t x = 0; x < EW; ++x) {
                        const size_t idx = (static_cast<size_t>(y) * EW + x) * 4U;
                        frame[idx + 0U] = static_cast<uint8_t>((x * 255U) / EW);
                        frame[idx + 1U] = static_cast<uint8_t>((y * 255U) / EH);
                        frame[idx + 2U] = 96U;
                        frame[idx + 3U] = 255U;
                    }
                }
                auto srcTex = makeTexture(dev.get(), EW, EH, DXGI_FORMAT_B8G8R8A8_UNORM,
                                          frame.data(), EW * 4U);
                ConvertRequest creq;
                creq.sourceTexture = srcTex.get();
                creq.sourceWidth = EW;
                creq.sourceHeight = EH;
                EXPECT(encConv.convert(creq));

                MftEncoder encoder(false);
                WinEncoderConfig cfg;
                cfg.codec = VideoCodec::H264;
                cfg.width = EW;
                cfg.height = EH;
                cfg.fps = 30;
                cfg.bitsPerSecond = 2'000'000ULL;
                cfg.maxFrameBytes = 64'000U;
                cfg.device = dev.get();
                cfg.context = ctx.get();
                cfg.nv12Texture = encConv.nv12Texture();
                cfg.splitYTexture = encConv.splitYTexture();
                cfg.splitUvTexture = encConv.splitUvTexture();

                const bool encInit = encoder.initialize(cfg, errDetail, errCode);
                EXPECT(encInit);
                if (encInit) {
                    WinEncodeInput in;
                    in.nv12Texture = encConv.nv12Texture();
                    in.splitYTexture = encConv.splitYTexture();
                    in.splitUvTexture = encConv.splitUvTexture();
                    in.forceKeyframe = true;
                    in.bitsPerSecond = 2'000'000ULL;

                    const WinEncodeOutput kf = encoder.encode(in);
                    EXPECT_EQ(kf.status, WinEncodeStatus::Ok);
                    EXPECT(!kf.annexB.empty());
                    EXPECT_EQ(whatReordering(VideoCodec::H264, kf.annexB), Reordering::SaysNone);
                    EXPECT(!containsH264Filler(kf.annexB));

                    // Amendment K (Again): identical still frame produces a compact P-frame.
                    in.forceKeyframe = false;
                    in.isAgain = true;
                    const WinEncodeOutput again = encoder.encode(in);
                    EXPECT_EQ(again.status, WinEncodeStatus::Ok);
                    EXPECT(!again.annexB.empty());
                    EXPECT(!containsH264Filler(again.annexB));
                    EXPECT(again.annexB.size() <= kf.annexB.size());

                    // Amendment J (BEHIND): bitrate change applies cleanly without error.
                    in.isAgain = false;
                    in.bitsPerSecond = 800'000ULL;
                    const WinEncodeOutput behind = encoder.encode(in);
                    EXPECT_EQ(behind.status, WinEncodeStatus::Ok);
                    EXPECT(!behind.annexB.empty());
                    EXPECT(!containsH264Filler(behind.annexB));
                    encoder.shutdown();
                }
            }
        }

        conv.shutdown();
    });
}

#else

int main() { return 0; }

#endif
