// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/win_com.h"
#include "test_util.h"

#include "../drivers/satdisplay/frames/frame_ring.h"
#include "../drivers/satdisplay/frames/ring_writer.h"

#include <d3d11.h>
#include <dxgi1_4.h>

#include <array>
#include <cstring>

using namespace satdisplay;
using namespace satdisplay::frames;

template <typename T> using WinComPtr = satellite::screen::win::ComPtr<T>;

static bool createWarpDevice(WinComPtr<ID3D11Device>& outDev,
                             WinComPtr<ID3D11DeviceContext>& outCtx, LUID& outLuid) {
    ID3D11Device* rawDev = nullptr;
    ID3D11DeviceContext* rawCtx = nullptr;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const HRESULT hr =
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          levels, 2, D3D11_SDK_VERSION, &rawDev, nullptr, &rawCtx);
    if (FAILED(hr) || rawDev == nullptr || rawCtx == nullptr) return false;
    outDev.reset(rawDev);
    outCtx.reset(rawCtx);

    WinComPtr<IDXGIDevice> dxgiDev;
    IDXGIDevice* rawDxgi = nullptr;
    if (FAILED(outDev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&rawDxgi))) ||
        rawDxgi == nullptr) {
        return false;
    }
    dxgiDev.reset(rawDxgi);
    WinComPtr<IDXGIAdapter> adapter;
    IDXGIAdapter* rawAdapter = nullptr;
    if (FAILED(dxgiDev->GetAdapter(&rawAdapter)) || rawAdapter == nullptr) return false;
    adapter.reset(rawAdapter);
    DXGI_ADAPTER_DESC desc{};
    adapter->GetDesc(&desc);
    outLuid = desc.AdapterLuid;
    return true;
}

static void test_warp_frame_ring_sdr_and_hdr10_metadata() {
    TEST("satdisplay FrameRing -> RingWriter -> RingReader: WARP zero-copy + HDR10 colorimetry");
    WinComPtr<ID3D11Device> dev;
    WinComPtr<ID3D11DeviceContext> ctx;
    LUID luid{};
    if (!createWarpDevice(dev, ctx, luid)) {
        // Software WARP unavailable in headless container; skip cleanly.
        return;
    }

    RingShape shape;
    shape.adapter = luid;
    shape.width = 320;
    shape.height = 200;
    shape.format = DXGI_FORMAT_R16G16B16A16_FLOAT;

    auto ring = FrameRing::make(shape, 7ULL);
    EXPECT(ring != nullptr);
    if (!ring) return;

    auto writer = RingWriter::open(ring, *dev.get());
    EXPECT(writer != nullptr);
    if (!writer) return;

    FramesReply grant{};
    EXPECT(ring->grant(GetCurrentProcess(), grant));

    auto reader = RingReader::open(grant, *dev.get());
    EXPECT(reader != nullptr);
    if (!reader) return;
    EXPECT_EQ(reader->width(), 320U);
    EXPECT_EQ(reader->height(), 200U);
    EXPECT_EQ(reader->format(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_EQ(reader->end(), RingEnd::Live);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 320;
    td.Height = 200;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* rawSrc = nullptr;
    ID3D11Texture2D* rawDst = nullptr;
    EXPECT(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rawSrc)));
    EXPECT(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rawDst)));
    WinComPtr<ID3D11Texture2D> srcTex(rawSrc);
    WinComPtr<ID3D11Texture2D> dstTex(rawDst);

    FrameTimes times;
    times.acquiredQpc = 1000ULL;
    times.presentQpc = 1100ULL;
    times.frameNumber = 1ULL;
    times.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    times.sdrWhiteNits = 240U;
    times.peakNits = 1000U;
    EXPECT_EQ(writer->write(*ctx.get(), *srcTex.get(), times), Written::Published);

    const std::optional<FrameSlot> taken = reader->take(*ctx.get(), *dstTex.get());
    EXPECT(taken.has_value());
    if (taken) {
        EXPECT_EQ(taken->frameNumber, 1ULL);
        EXPECT_EQ(taken->colorSpace,
                  static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
        EXPECT_EQ(taken->sdrWhiteNits, 240U);
        EXPECT_EQ(taken->peakNits, 1000U);
    }

    ring->end(RingEnd::DisplayGone);
    EXPECT_EQ(reader->end(), RingEnd::DisplayGone);
}

int main() {
    return satellite::test::runMain("test_satdisplay_ring",
                                    []() { test_warp_frame_ring_sdr_and_hdr10_metadata(); });
}

#else
int main() { return 0; }
#endif
