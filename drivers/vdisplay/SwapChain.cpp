// SPDX-License-Identifier: LGPL-3.0-or-later

// Swap-chain drain loop, 3-slot NV12/P010 GPU staging pool, zero-copy direct
// bypass with 100 ms hold ceiling, and in-driver encode publication into
// VDisplayAuRing for SatelliteVDisplay.dll.
#include "SwapChain.h"

#include "HardwareCursor.h"
#include "SharedMemoryBridge.h"
#include "core/screen/vdisplay_recovery.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

namespace satellite::vdisplay {

namespace {

using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                             const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                      ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                      ID3DBlob**);
using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);

constexpr const char* kPoolConvertHlsl = R"hlsl(
cbuffer PoolCb : register(b0)
{
    float4 gDstSize;    // 1/dstW, 1/dstH, dstW, dstH
    uint4  gFlags;      // x: colorSpace (0=SDR, 1=HDR10_PQ, 2=SCRGB_FP16), y: cursorComposite
    float4 gCursorRect; // x, y, 1/w, 1/h in destination pixels
};

Texture2D<float4> gSrc : register(t0);
Texture2D<float4> gCursor : register(t1);
SamplerState gLin : register(s0);

struct VsOut { float4 pos : SV_Position; };

VsOut VS_FullScreen(uint vid : SV_VertexID)
{
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float linearNitsToPq(float nits)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float y = saturate(nits / 10000.0);
    if (y <= 0.0) return 0.0;
    float yp = pow(y, m1);
    return saturate(pow((c1 + c2 * yp) / (1.0 + c3 * yp), m2));
}

float3 bt709ToBt2020Linear(float3 c)
{
    return max(float3(
        0.6274040 * c.r + 0.3292820 * c.g + 0.0433136 * c.b,
        0.0690970 * c.r + 0.9195400 * c.g + 0.0113612 * c.b,
        0.0163916 * c.r + 0.0880132 * c.g + 0.8955950 * c.b), 0.0);
}

float3 blendCursor(float3 baseRgb, float2 dstPixel)
{
    if (gFlags.y == 0u) return baseRgb;
    float2 cuv = (dstPixel - gCursorRect.xy) * gCursorRect.zw;
    if (cuv.x < 0.0 || cuv.y < 0.0 || cuv.x >= 1.0 || cuv.y >= 1.0) return baseRgb;
    float4 cur = gCursor.SampleLevel(gLin, cuv, 0.0);
    return lerp(baseRgb, cur.rgb, cur.a);
}

float3 samplePq2020(float2 dstPixel)
{
    float2 uv = dstPixel * gDstSize.xy;
    float3 raw = gSrc.SampleLevel(gLin, uv, 0.0).rgb;
    if (gFlags.x == 2u)
    {
        float3 n2020 = bt709ToBt2020Linear(max(raw, 0.0) * 80.0);
        float3 pq = float3(linearNitsToPq(n2020.r), linearNitsToPq(n2020.g), linearNitsToPq(n2020.b));
        return blendCursor(pq, dstPixel);
    }
    return blendCursor(saturate(raw), dstPixel);
}

float4 PS_Y(VsOut i) : SV_Target
{
    float3 rgb = blendCursor(saturate(gSrc.SampleLevel(gLin, i.pos.xy * gDstSize.xy, 0.0).rgb), i.pos.xy);
    float y = (16.0 + 219.0 * dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 255.0;
    return float4(clamp(y, 16.0 / 255.0, 235.0 / 255.0), 0.0, 0.0, 1.0);
}

float4 PS_UV(VsOut i) : SV_Target
{
    float2 dstPixel = floor(i.pos.xy) * 2.0 + 1.0;
    float2 uv = dstPixel * gDstSize.xy;
    float3 rgb = blendCursor(saturate(gSrc.SampleLevel(gLin, uv, 0.0).rgb), dstPixel);
    float cb = (128.0 + 224.0 * dot(rgb, float3(-0.114572106, -0.385427894, 0.5))) / 255.0;
    float cr = (128.0 + 224.0 * dot(rgb, float3(0.5, -0.454152908, -0.045847092))) / 255.0;
    return float4(clamp(cb, 16.0 / 255.0, 240.0 / 255.0),
                  clamp(cr, 16.0 / 255.0, 240.0 / 255.0), 0.0, 1.0);
}

float4 PS_Y_P010(VsOut i) : SV_Target
{
    float3 pq = samplePq2020(i.pos.xy);
    float y10 = clamp(round(64.0 + 876.0 * dot(pq, float3(0.2627, 0.6780, 0.0593))), 64.0, 940.0);
    return float4((y10 * 64.0) / 65535.0, 0.0, 0.0, 1.0);
}

float4 PS_UV_P010(VsOut i) : SV_Target
{
    float2 dstPixel = floor(i.pos.xy) * 2.0 + 1.0;
    float3 pq = samplePq2020(dstPixel);
    float cb10 = clamp(round(512.0 + 896.0 * dot(pq, float3(-0.139630062, -0.360369938, 0.5))), 64.0, 960.0);
    float cr10 = clamp(round(512.0 + 896.0 * dot(pq, float3(0.5, -0.459785705, -0.040214295))), 64.0, 960.0);
    return float4((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0, 0.0, 1.0);
}
)hlsl";

struct alignas(16) PoolCb {
    float dstSize[4]{};
    uint32_t flags[4]{};
    float cursorRect[4]{};
};

uint64_t qpcTicks() noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceCounter(&li) == 0 || li.QuadPart < 0) return 0ULL;
    return static_cast<uint64_t>(li.QuadPart);
}

} // namespace

SwapChainProcessor::SwapChainProcessor(DeviceContext* ctx, IDDCX_SWAPCHAIN swapChain,
                                       HANDLE availableBufferEvent,
                                       HANDLE cursorDirtyEvent) noexcept
    : ctx_(ctx), swapChain_(swapChain), availableBufferEvent_(availableBufferEvent),
      cursorDirtyEvent_(cursorDirtyEvent) {}

SwapChainProcessor::~SwapChainProcessor() { stop(); }

NTSTATUS SwapChainProcessor::start() noexcept {
    stop();
    if (ctx_ == nullptr || swapChain_ == nullptr || availableBufferEvent_ == nullptr) {
        return STATUS_INVALID_PARAMETER;
    }

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stopEvent_ == nullptr || wakeEvent_ == nullptr) {
        stop();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    captureOnlyMode_.store(!ctx_->inDriverEncodeEnabled.load(std::memory_order_acquire),
                           std::memory_order_release);
    running_.store(true, std::memory_order_release);
    workerThread_ = std::thread([this]() { processingLoop(); });
    return STATUS_SUCCESS;
}

void SwapChainProcessor::stop() noexcept {
    running_.store(false, std::memory_order_release);
    if (stopEvent_ != nullptr) SetEvent(stopEvent_);
    if (workerThread_.joinable()) workerThread_.join();
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void SwapChainProcessor::requestReset(VDisplayResetKind kind) noexcept {
    pendingReset_.store(static_cast<uint32_t>(kind), std::memory_order_release);
    if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);
}

bool SwapChainProcessor::initD3D11Device() noexcept {
    releaseD3D11();

    dxgiMod_ = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    d3d11Mod_ = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    d3dCompilerMod_ = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dxgiMod_ == nullptr || d3d11Mod_ == nullptr) return false;

    auto* createFactory =
        reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgiMod_, "CreateDXGIFactory1"));
    auto* createDevice =
        reinterpret_cast<D3D11CreateDeviceFn>(GetProcAddress(d3d11Mod_, "D3D11CreateDevice"));
    if (createFactory == nullptr || createDevice == nullptr) return false;

    IDXGIFactory1* factory = nullptr;
    if (FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        factory == nullptr) {
        return false;
    }

    IDXGIAdapter1* chosenAdapter = nullptr;
    const bool hasPreferredLuid =
        (ctx_->renderAdapterLuid.LowPart != 0U || ctx_->renderAdapterLuid.HighPart != 0);
    for (UINT i = 0U; true; ++i) {
        IDXGIAdapter1* cand = nullptr;
        if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND || cand == nullptr) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(cand->GetDesc1(&desc))) {
            if (hasPreferredLuid && desc.AdapterLuid.LowPart == ctx_->renderAdapterLuid.LowPart &&
                desc.AdapterLuid.HighPart == ctx_->renderAdapterLuid.HighPart) {
                if (chosenAdapter != nullptr) chosenAdapter->Release();
                chosenAdapter = cand;
                break;
            }
            if (chosenAdapter == nullptr && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0U) {
                chosenAdapter = cand;
                continue;
            }
        }
        cand->Release();
    }
    factory->Release();

    constexpr D3D_FEATURE_LEVEL LEVELS[2] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr =
        createDevice(chosenAdapter,
                     chosenAdapter != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                     nullptr, flags, LEVELS, 2U, D3D11_SDK_VERSION, &device_, &fl, &context_);
    if (chosenAdapter != nullptr) chosenAdapter->Release();
    if (FAILED(hr) || device_ == nullptr || context_ == nullptr) return false;

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(
            device_->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) &&
        mt != nullptr) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice),
                                       reinterpret_cast<void**>(&dxgiDevice))) ||
        dxgiDevice == nullptr) {
        return false;
    }

    IDARG_IN_SWAPCHAINSETDEVICE setDev{};
    setDev.pDevice = dxgiDevice;
    const HRESULT bindHr = IddCxSwapChainSetDevice(swapChain_, &setDev);
    dxgiDevice->Release();
    if (FAILED(bindHr)) return false;

    // Compile fused NV12 / P010 shaders for the 3-slot staging pool.
    if (d3dCompilerMod_ != nullptr) {
        auto* compileFn =
            reinterpret_cast<D3DCompileFn>(GetProcAddress(d3dCompilerMod_, "D3DCompile"));
        if (compileFn != nullptr) {
            auto compileOne = [&](const char* entry, const char* target,
                                  ID3DBlob** outBlob) noexcept {
                ID3DBlob* err = nullptr;
                const HRESULT chr = compileFn(kPoolConvertHlsl, std::strlen(kPoolConvertHlsl),
                                              "vdisplay_pool.hlsl", nullptr, nullptr, entry, target,
                                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0U, outBlob, &err);
                if (err != nullptr) err->Release();
                return SUCCEEDED(chr) && *outBlob != nullptr;
            };
            ID3DBlob* bVs = nullptr;
            ID3DBlob* bY = nullptr;
            ID3DBlob* bUv = nullptr;
            ID3DBlob* bYP010 = nullptr;
            ID3DBlob* bUvP010 = nullptr;
            if (compileOne("VS_FullScreen", "vs_5_0", &bVs)) {
                (void)device_->CreateVertexShader(bVs->GetBufferPointer(), bVs->GetBufferSize(),
                                                  nullptr, &vs_);
                bVs->Release();
            }
            if (compileOne("PS_Y", "ps_5_0", &bY)) {
                (void)device_->CreatePixelShader(bY->GetBufferPointer(), bY->GetBufferSize(),
                                                 nullptr, &psY_);
                bY->Release();
            }
            if (compileOne("PS_UV", "ps_5_0", &bUv)) {
                (void)device_->CreatePixelShader(bUv->GetBufferPointer(), bUv->GetBufferSize(),
                                                 nullptr, &psUv_);
                bUv->Release();
            }
            if (compileOne("PS_Y_P010", "ps_5_0", &bYP010)) {
                (void)device_->CreatePixelShader(bYP010->GetBufferPointer(),
                                                 bYP010->GetBufferSize(), nullptr, &psYP010_);
                bYP010->Release();
            }
            if (compileOne("PS_UV_P010", "ps_5_0", &bUvP010)) {
                (void)device_->CreatePixelShader(bUvP010->GetBufferPointer(),
                                                 bUvP010->GetBufferSize(), nullptr, &psUvP010_);
                bUvP010->Release();
            }
        }
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    (void)device_->CreateSamplerState(&samp, &sampler_);

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(PoolCb);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    (void)device_->CreateBuffer(&cbDesc, nullptr, &constBuf_);

    return true;
}

bool SwapChainProcessor::initStagingPool(uint32_t width, uint32_t height, bool hdr10) noexcept {
    if (device_ == nullptr || width < 2U || height < 2U) return false;
    if (poolWidth_ == width && poolHeight_ == height && poolHdr10_ == hdr10 &&
        pool_[0].texture != nullptr) {
        return true;
    }

    releaseStagingPool();
    const DXGI_FORMAT texFmt = hdr10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    const DXGI_FORMAT yRtvFmt = hdr10 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT uvRtvFmt = hdr10 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

    for (PoolSlot& slot : pool_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1U;
        td.ArraySize = 1U;
        td.Format = texFmt;
        td.SampleDesc.Count = 1U;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &slot.texture)) ||
            slot.texture == nullptr) {
            releaseStagingPool();
            return false;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rtvY{};
        rtvY.Format = yRtvFmt;
        rtvY.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_RENDER_TARGET_VIEW_DESC rtvUv{};
        rtvUv.Format = uvRtvFmt;
        rtvUv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(slot.texture, &rtvY, &slot.rtvY)) ||
            FAILED(device_->CreateRenderTargetView(slot.texture, &rtvUv, &slot.rtvUv))) {
            releaseStagingPool();
            return false;
        }
        slot.valid = false;
    }

    poolWidth_ = width;
    poolHeight_ = height;
    poolHdr10_ = hdr10;
    nextPoolSlot_ = 0U;
    newestPoolSlot_ = -1;
    return true;
}

void SwapChainProcessor::releaseSrvCache() noexcept {
    for (SrvCacheEntry& entry : srvCache_) {
        if (entry.srv != nullptr) {
            entry.srv->Release();
            entry.srv = nullptr;
        }
        entry.texture = nullptr;
    }
    srvCacheNextEvict_ = 0U;
    srvCacheW_ = 0U;
    srvCacheH_ = 0U;
    srvCacheFmt_ = DXGI_FORMAT_UNKNOWN;
}

ID3D11ShaderResourceView* SwapChainProcessor::getOrCreateSrv(ID3D11Texture2D* srcTex, uint32_t srcW,
                                                             uint32_t srcH,
                                                             DXGI_FORMAT srcFmt) noexcept {
    if (device_ == nullptr || srcTex == nullptr) return nullptr;
    if (srcW != srvCacheW_ || srcH != srvCacheH_ || srcFmt != srvCacheFmt_) {
        releaseSrvCache();
        srvCacheW_ = srcW;
        srvCacheH_ = srcH;
        srvCacheFmt_ = srcFmt;
    }
    for (const SrvCacheEntry& entry : srvCache_) {
        if (entry.texture == srcTex && entry.srv != nullptr) return entry.srv;
    }
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(device_->CreateShaderResourceView(srcTex, nullptr, &srv)) || srv == nullptr) {
        return nullptr;
    }
    size_t target = SWAPCHAIN_SRV_CACHE_SLOTS;
    for (size_t i = 0U; i < SWAPCHAIN_SRV_CACHE_SLOTS; ++i) {
        if (srvCache_[i].srv == nullptr) {
            target = i;
            break;
        }
    }
    if (target == SWAPCHAIN_SRV_CACHE_SLOTS) {
        target = srvCacheNextEvict_ % SWAPCHAIN_SRV_CACHE_SLOTS;
        srvCacheNextEvict_ = (target + 1U) % SWAPCHAIN_SRV_CACHE_SLOTS;
        if (srvCache_[target].srv != nullptr) srvCache_[target].srv->Release();
    }
    srvCache_[target] = {srcTex, srv};
    return srv;
}

void SwapChainProcessor::releaseCursorOverlay() noexcept {
    if (cursorSrv_ != nullptr) {
        cursorSrv_->Release();
        cursorSrv_ = nullptr;
    }
    if (cursorTex_ != nullptr) {
        cursorTex_->Release();
        cursorTex_ = nullptr;
    }
    cursorTexW_ = 0U;
    cursorTexH_ = 0U;
    cursorShapeGen_ = 0U;
}

void SwapChainProcessor::updateCursorOverlayTexture(bool cursorSeparate) noexcept {
    if (cursorSeparate || ctx_ == nullptr || !ctx_->cursor || device_ == nullptr ||
        context_ == nullptr) {
        return;
    }
    const bool shapeChanged = ctx_->cursor->copySoftwareOverlay(cursorOverlay_, cursorShapeGen_);
    if (!shapeChanged) return;
    if (cursorOverlay_.width == 0U || cursorOverlay_.height == 0U ||
        cursorOverlay_.pitch < cursorOverlay_.width * 4U ||
        cursorOverlay_.shapeLen < cursorOverlay_.pitch * cursorOverlay_.height) {
        return;
    }
    if (cursorOverlay_.kind != satellite::screen::CursorShapeKind::Color) { return; }

    if (cursorTex_ == nullptr || cursorTexW_ != cursorOverlay_.width ||
        cursorTexH_ != cursorOverlay_.height) {
        if (cursorSrv_ != nullptr) {
            cursorSrv_->Release();
            cursorSrv_ = nullptr;
        }
        if (cursorTex_ != nullptr) {
            cursorTex_->Release();
            cursorTex_ = nullptr;
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = cursorOverlay_.width;
        td.Height = cursorOverlay_.height;
        td.MipLevels = 1U;
        td.ArraySize = 1U;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1U;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{};
        initData.pSysMem = cursorOverlay_.shapeBytes.data();
        initData.SysMemPitch = cursorOverlay_.pitch;
        if (SUCCEEDED(device_->CreateTexture2D(&td, &initData, &cursorTex_)) &&
            cursorTex_ != nullptr) {
            if (FAILED(device_->CreateShaderResourceView(cursorTex_, nullptr, &cursorSrv_))) {
                cursorTex_->Release();
                cursorTex_ = nullptr;
                cursorSrv_ = nullptr;
                cursorTexW_ = 0U;
                cursorTexH_ = 0U;
                return;
            }
            cursorTexW_ = cursorOverlay_.width;
            cursorTexH_ = cursorOverlay_.height;
        }
    } else {
        context_->UpdateSubresource(cursorTex_, 0U, nullptr, cursorOverlay_.shapeBytes.data(),
                                    cursorOverlay_.pitch, 0U);
    }
}

bool SwapChainProcessor::runFusedConvertPass(ID3D11Texture2D* srcTex, uint32_t srcW, uint32_t srcH,
                                             DXGI_FORMAT srcFmt, uint32_t slotIdx, bool hdr10Output,
                                             bool cursorSeparate) noexcept {
    if (device_ == nullptr || context_ == nullptr || srcTex == nullptr ||
        slotIdx >= SWAPCHAIN_POOL_SLOTS || vs_ == nullptr || sampler_ == nullptr ||
        constBuf_ == nullptr) {
        return false;
    }
    ID3D11PixelShader* shaderY = hdr10Output ? psYP010_ : psY_;
    ID3D11PixelShader* shaderUv = hdr10Output ? psUvP010_ : psUv_;
    if (shaderY == nullptr || shaderUv == nullptr) return false;

    PoolSlot& slot = pool_[slotIdx];
    if (slot.rtvY == nullptr || slot.rtvUv == nullptr) return false;

    ID3D11ShaderResourceView* srcSrv = getOrCreateSrv(srcTex, srcW, srcH, srcFmt);
    if (srcSrv == nullptr) return false;

    updateCursorOverlayTexture(cursorSeparate);
    const bool drawCursor = !cursorSeparate && cursorOverlay_.visible && cursorSrv_ != nullptr &&
                            cursorTexW_ > 0U && cursorTexH_ > 0U && srcW > 0U && srcH > 0U;

    PoolCb cb{};
    cb.dstSize[0] = 1.0f / static_cast<float>(poolWidth_);
    cb.dstSize[1] = 1.0f / static_cast<float>(poolHeight_);
    cb.dstSize[2] = static_cast<float>(poolWidth_);
    cb.dstSize[3] = static_cast<float>(poolHeight_);
    cb.flags[0] = (srcFmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                      ? 2U
                      : ((srcFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? 1U : 0U);
    cb.flags[1] = drawCursor ? 1U : 0U;
    if (drawCursor) {
        const float scaleX = static_cast<float>(poolWidth_) / static_cast<float>(srcW);
        const float scaleY = static_cast<float>(poolHeight_) / static_cast<float>(srcH);
        const float curW = std::max(1.0f, static_cast<float>(cursorTexW_) * scaleX);
        const float curH = std::max(1.0f, static_cast<float>(cursorTexH_) * scaleY);
        cb.cursorRect[0] = static_cast<float>(cursorOverlay_.x) * scaleX;
        cb.cursorRect[1] = static_cast<float>(cursorOverlay_.y) * scaleY;
        cb.cursorRect[2] = 1.0f / curW;
        cb.cursorRect[3] = 1.0f / curH;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context_->Map(constBuf_, 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped))) {
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        context_->Unmap(constBuf_, 0U);
    }

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_, nullptr, 0U);
    context_->PSSetConstantBuffers(0U, 1U, &constBuf_);
    ID3D11ShaderResourceView* srvs[2] = {srcSrv, drawCursor ? cursorSrv_ : nullptr};
    context_->PSSetShaderResources(0U, 2U, srvs);
    context_->PSSetSamplers(0U, 1U, &sampler_);

    D3D11_VIEWPORT vpY{0.0f, 0.0f, static_cast<float>(poolWidth_), static_cast<float>(poolHeight_),
                       0.0f, 1.0f};
    context_->RSSetViewports(1U, &vpY);
    context_->OMSetRenderTargets(1U, &slot.rtvY, nullptr);
    context_->PSSetShader(shaderY, nullptr, 0U);
    context_->Draw(3U, 0U);

    D3D11_VIEWPORT vpUv{
        0.0f, 0.0f, static_cast<float>(poolWidth_ / 2U), static_cast<float>(poolHeight_ / 2U),
        0.0f, 1.0f};
    context_->RSSetViewports(1U, &vpUv);
    context_->OMSetRenderTargets(1U, &slot.rtvUv, nullptr);
    context_->PSSetShader(shaderUv, nullptr, 0U);
    context_->Draw(3U, 0U);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
    context_->OMSetRenderTargets(1U, &nullRtv, nullptr);
    context_->PSSetShaderResources(0U, 2U, nullSrvs);
    return true;
}

void SwapChainProcessor::releaseStagingPool() noexcept {
    // Unregister cached NVENC resources before releasing pool textures so a
    // reallocated D3D11 texture at the same address cannot hit a stale registration.
    if (encoder_) { encoder_->unregisterAllResources(); }
    releaseSrvCache();
    for (PoolSlot& slot : pool_) {
        if (slot.rtvY != nullptr) {
            slot.rtvY->Release();
            slot.rtvY = nullptr;
        }
        if (slot.rtvUv != nullptr) {
            slot.rtvUv->Release();
            slot.rtvUv = nullptr;
        }
        if (slot.texture != nullptr) {
            slot.texture->Release();
            slot.texture = nullptr;
        }
        slot.valid = false;
    }
    poolWidth_ = 0U;
    poolHeight_ = 0U;
    newestPoolSlot_ = -1;
    poolFresh_ = false;
}

void SwapChainProcessor::releaseD3D11() noexcept {
    if (encoder_) {
        encoder_->shutdown();
        encoder_.reset();
    }
    releaseStagingPool();
    releaseCursorOverlay();
    auto safeRel = [](auto*& ptr) noexcept {
        if (ptr != nullptr) {
            ptr->Release();
            ptr = nullptr;
        }
    };
    safeRel(constBuf_);
    safeRel(sampler_);
    safeRel(psUvP010_);
    safeRel(psYP010_);
    safeRel(psUv_);
    safeRel(psY_);
    safeRel(vs_);
    safeRel(context_);
    safeRel(device_);
    if (d3dCompilerMod_ != nullptr) {
        FreeLibrary(d3dCompilerMod_);
        d3dCompilerMod_ = nullptr;
    }
    if (d3d11Mod_ != nullptr) {
        FreeLibrary(d3d11Mod_);
        d3d11Mod_ = nullptr;
    }
    if (dxgiMod_ != nullptr) {
        FreeLibrary(dxgiMod_);
        dxgiMod_ = nullptr;
    }
}

bool SwapChainProcessor::acquireNextBuffer(ID3D11Texture2D** outTex, uint64_t& outPresentQpc,
                                           bool& outHdr10Surface) noexcept {
    *outTex = nullptr;
    outPresentQpc = qpcTicks();
    outHdr10Surface = false;

    if (ctx_->iddcxMajor > 1U || (ctx_->iddcxMajor == 1U && ctx_->iddcxMinor >= 10U)) {
        IDARG_IN_RELEASEANDACQUIREBUFFER2 in2{};
        in2.Size = sizeof(in2);
        IDARG_OUT_RELEASEANDACQUIREBUFFER2 out2{};
        const HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer2(swapChain_, &in2, &out2);
        if (FAILED(hr) || out2.MetaData.pSurface == nullptr) return false;
        outPresentQpc = static_cast<uint64_t>(out2.MetaData.PresentDisplayQPCTime);
        outHdr10Surface =
            (out2.MetaData.SurfaceColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        const HRESULT qhr = out2.MetaData.pSurface->QueryInterface(
            __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(outTex));
        out2.MetaData.pSurface->Release();
        return SUCCEEDED(qhr) && *outTex != nullptr;
    }

    IDARG_OUT_RELEASEANDACQUIREBUFFER out1{};
    const HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer(swapChain_, &out1);
    if (FAILED(hr) || out1.MetaData.pSurface == nullptr) return false;
    outPresentQpc = static_cast<uint64_t>(out1.MetaData.PresentDisplayQPCTime);
    const HRESULT qhr = out1.MetaData.pSurface->QueryInterface(__uuidof(ID3D11Texture2D),
                                                               reinterpret_cast<void**>(outTex));
    out1.MetaData.pSurface->Release();
    return SUCCEEDED(qhr) && *outTex != nullptr;
}

void SwapChainProcessor::finishFrame() noexcept {
    (void)IddCxSwapChainFinishedProcessingFrame(swapChain_);
}

void SwapChainProcessor::processingLoop() {
    HMODULE avrtMod = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HANDLE mmcss = nullptr;
    AvRevertMmThreadCharacteristicsFn revertMmcss = nullptr;
    if (avrtMod != nullptr) {
        auto* setMmcss = reinterpret_cast<AvSetMmThreadCharacteristicsWFn>(
            GetProcAddress(avrtMod, "AvSetMmThreadCharacteristicsW"));
        revertMmcss = reinterpret_cast<AvRevertMmThreadCharacteristicsFn>(
            GetProcAddress(avrtMod, "AvRevertMmThreadCharacteristics"));
        if (setMmcss != nullptr) {
            DWORD taskIdx = 0U;
            mmcss = setMmcss(L"Games", &taskIdx);
        }
    }

    if (initD3D11Device()) {
        if (ctx_->realtimeGpuPrioEnabled.load(std::memory_order_acquire) && device_ != nullptr) {
            IDXGIDevice* prioDev = nullptr;
            if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice),
                                                  reinterpret_cast<void**>(&prioDev))) &&
                prioDev != nullptr) {
                IDARG_IN_SETREALTIMEGPUPRIORITY prio{};
                prio.pDevice = prioDev;
                if (SUCCEEDED(IddCxSetRealtimeGPUPriority(swapChain_, &prio))) {
                    realtimeGpuPrioActive_.store(true, std::memory_order_release);
                }
                prioDev->Release();
            }
        }
        encoder_ = std::make_unique<InDriverEncoder>();

        uint64_t lastStatusQpc = 0ULL;
        const uint64_t freq = (ctx_->bridge && ctx_->bridge->qpcFrequency() > 0ULL)
                                  ? ctx_->bridge->qpcFrequency()
                                  : 10'000'000ULL;

        while (running_.load(std::memory_order_acquire)) {
            // Apply any requested recovery reset immediately.
            const uint32_t resetVal = pendingReset_.exchange(0U, std::memory_order_acq_rel);
            if (resetVal != 0U) {
                const auto kind = static_cast<VDisplayResetKind>(resetVal);
                int64_t err = 0;
                if (kind == VDisplayResetKind::ResetEncoderInPlace && encoder_) {
                    (void)encoder_->resetInPlace(err);
                } else if (kind == VDisplayResetKind::RecycleSwapChainPool) {
                    bypassDisabled_.store(true, std::memory_order_release);
                    releaseStagingPool();
                } else if (kind == VDisplayResetKind::DisableZeroCopyBypass) {
                    bypassDisabled_.store(true, std::memory_order_release);
                } else if (kind == VDisplayResetKind::SwitchToCaptureOnly) {
                    captureOnlyMode_.store(true, std::memory_order_release);
                    if (encoder_) encoder_->shutdown();
                }
            }

            HANDLE waits[5] = {stopEvent_, availableBufferEvent_, wakeEvent_, nullptr, nullptr};
            DWORD waitCount = 3U;
            if (cursorDirtyEvent_ != nullptr) { waits[waitCount++] = cursorDirtyEvent_; }
            if (ctx_->bridge && ctx_->bridge->orderEvent() != nullptr) {
                waits[waitCount++] = ctx_->bridge->orderEvent();
            }

            const DWORD res = WaitForMultipleObjectsEx(waitCount, waits, FALSE, 250U, FALSE);
            if (res == WAIT_OBJECT_0 || !running_.load(std::memory_order_acquire)) break;

            satellite::screen::VDisplayOrderSnapshot order{};
            const bool haveOrder = ctx_->bridge && ctx_->bridge->readLatestOrder(order) &&
                                   order.orderId != 0U && order.orderId != lastOrderId_;

            if (cursorDirtyEvent_ != nullptr && res == WAIT_OBJECT_0 + 3U) {
                cursorDirty_ = true;
                if (ctx_->bridge && ctx_->bridge->attached()) {
                    ctx_->bridge->notifySurfaceReady();
                }
            }

            if (res == WAIT_OBJECT_0 + 1U) {
                ID3D11Texture2D* acquired = nullptr;
                uint64_t presentQpc = 0ULL;
                bool hdrSurface = false;
                if (acquireNextBuffer(&acquired, presentQpc, hdrSurface) && acquired != nullptr) {
                    D3D11_TEXTURE2D_DESC sd{};
                    acquired->GetDesc(&sd);

                    const bool capOnly = captureOnlyMode_.load(std::memory_order_acquire);
                    if (!capOnly && ctx_->bridge && ctx_->bridge->attached()) {
                        const uint32_t encW =
                            (order.encodeWidth >= 2U) ? order.encodeWidth : sd.Width;
                        const uint32_t encH =
                            (order.encodeHeight >= 2U) ? order.encodeHeight : sd.Height;
                        const bool wantHdr10 = (order.hdr10 != 0U) && hdrSurface;

                        if (encoder_ && !encoder_->initialized()) {
                            InDriverEncodeConfig ecfg{};
                            ecfg.width = encW;
                            ecfg.height = encH;
                            ecfg.fps = std::max(order.encodeFps, 60U);
                            ecfg.bitsPerSecond =
                                order.bitsPerSecond > 0ULL ? order.bitsPerSecond : 20'000'000ULL;
                            ecfg.codec = order.codec;
                            ecfg.hdr10 = wantHdr10;
                            ecfg.device = device_;
                            ecfg.context = context_;
                            int64_t encErr = 0;
                            if (!encoder_->initialize(ecfg, encErr)) {
                                // Cleanly drop into capture-only mode so satellite.exe's DXGI
                                // capture takes over without killing the virtual monitor.
                                captureOnlyMode_.store(true, std::memory_order_release);
                            }
                        }

                        const bool canBypass = !captureOnlyMode_.load(std::memory_order_acquire) &&
                                               !bypassDisabled_.load(std::memory_order_acquire) &&
                                               encoder_ && encoder_->initialized() && haveOrder &&
                                               sd.Width == encW && sd.Height == encH &&
                                               encoder_->supportsDirectBypass(sd.Format) &&
                                               (order.cursorSeparate != 0U);

                        if (canBypass) {
                            bypassActive_.store(true, std::memory_order_release);
                            const uint64_t holdStart = qpcTicks();
                            struct DirectCtx {
                                SharedMemoryBridge* bridge;
                                satellite::screen::VDisplayAuSlotHeader* hdr;
                            };
                            satellite::screen::VDisplayAuSlotHeader hdr{};
                            hdr.orderId = order.orderId;
                            hdr.frame = order.frame;
                            hdr.refFrame = order.refFrame;
                            hdr.captureWaitUs = static_cast<uint32_t>(
                                satellite::screen::qpcDeltaToUs(holdStart, presentQpc, freq));
                            hdr.captureQpc = presentQpc;
                            hdr.errorStage = 1U;
                            DirectCtx dctx{ctx_->bridge.get(), &hdr};

                            InDriverEncodeFrame ef{};
                            ef.surface = acquired;
                            ef.orderId = order.orderId;
                            ef.frame = order.frame;
                            ef.refFrame = order.refFrame;
                            ef.kind = order.kind;
                            ef.bitsPerSecond = order.bitsPerSecond;
                            ef.targetBytes = order.targetBytes;
                            ef.maxBytes = order.maxBytes;
                            ef.captureQpc = presentQpc;
                            ef.captureWaitUs = hdr.captureWaitUs;
                            ef.directPublish = [](void* raw, std::span<const uint8_t> annexB,
                                                  bool keyframe, bool hdr10,
                                                  uint32_t encodeUs) noexcept {
                                auto* c = static_cast<DirectCtx*>(raw);
                                c->hdr->refFrame = keyframe ? 0U : c->hdr->refFrame;
                                c->hdr->encodeUs = encodeUs;
                                c->hdr->flags =
                                    satellite::screen::VDISPLAY_AU_FLAG_CHANGED |
                                    (keyframe ? satellite::screen::VDISPLAY_AU_FLAG_KEYFRAME : 0U) |
                                    (hdr10 ? satellite::screen::VDISPLAY_AU_FLAG_HDR10 : 0U);
                                (void)c->bridge->publishAccessUnit(*c->hdr, annexB);
                            };
                            ef.directPublishCtx = &dctx;
                            const InDriverEncodeResult encRes = encoder_->encode(ef);
                            const uint64_t holdEnd = qpcTicks();
                            const uint64_t holdUs =
                                satellite::screen::qpcDeltaToUs(holdEnd, holdStart, freq);

                            // Strict 100 ms zero-copy bypass ceiling: never stall DWM!
                            if (holdUs > satellite::screen::VDISPLAY_BYPASS_HOLD_CAP_US) {
                                bypassDisabled_.store(true, std::memory_order_release);
                                bypassActive_.store(false, std::memory_order_release);
                            }
                            finishFrame();
                            acquired->Release();

                            if (!encRes.ok) {
                                hdr.encodeUs = encRes.encodeUs;
                                hdr.errorCode = encRes.errorCode;
                                hdr.flags = satellite::screen::VDISPLAY_AU_FLAG_FAILED;
                                ctx_->bridge->publishAccessUnit(hdr, {});
                            } else if (!encRes.publishedDirect) {
                                hdr.refFrame = encRes.keyframe ? 0U : order.refFrame;
                                hdr.encodeUs = encRes.encodeUs;
                                hdr.flags =
                                    satellite::screen::VDISPLAY_AU_FLAG_CHANGED |
                                    (encRes.keyframe ? satellite::screen::VDISPLAY_AU_FLAG_KEYFRAME
                                                     : 0U) |
                                    (encRes.hdr10 ? satellite::screen::VDISPLAY_AU_FLAG_HDR10 : 0U);
                                ctx_->bridge->publishAccessUnit(hdr, encRes.annexB);
                            }
                            poolFresh_ = false;
                            cursorDirty_ = false;
                            lastOrderId_ = order.orderId;
                            continue;
                        }

                        // 3-slot GPU pool path: convert into free slot, immediately release
                        // swap-chain frame back to DWM, retain newest slot for Again/Keyframe.
                        bypassActive_.store(false, std::memory_order_release);
                        if (initStagingPool(encW, encH, wantHdr10)) {
                            const uint32_t slotIdx = nextPoolSlot_;
                            if (runFusedConvertPass(acquired, sd.Width, sd.Height, sd.Format,
                                                    slotIdx, wantHdr10,
                                                    order.cursorSeparate != 0U)) {
                                const uint64_t doneQpc = qpcTicks();
                                pool_[slotIdx].captureQpc = presentQpc;
                                pool_[slotIdx].captureWaitUs = static_cast<uint32_t>(
                                    satellite::screen::qpcDeltaToUs(doneQpc, presentQpc, freq));
                                pool_[slotIdx].valid = true;
                                newestPoolSlot_ = static_cast<int32_t>(slotIdx);
                                nextPoolSlot_ = (nextPoolSlot_ + 1U) % SWAPCHAIN_POOL_SLOTS;
                                poolFresh_ = true;
                                ctx_->bridge->notifySurfaceReady();
                            }
                        }
                    }

                    finishFrame();
                    acquired->Release();
                }
            }

            // Answer any pending order from the retained newest 3-slot pool buffer.
            // Next (kind == 0) only encodes when a fresh DWM frame or cursor overlay
            // arrived, preventing a static desktop from spinning at 100% FPS.
            // Repair / Keyframe / Again (kind != 0) encode immediately from newest slot.
            const bool orderAllowed = (order.kind != 0U) || poolFresh_ || cursorDirty_;
            if (haveOrder && orderAllowed && !captureOnlyMode_.load(std::memory_order_acquire) &&
                encoder_ && encoder_->initialized() && newestPoolSlot_ >= 0 &&
                pool_[static_cast<size_t>(newestPoolSlot_)].valid) {
                const PoolSlot& newest = pool_[static_cast<size_t>(newestPoolSlot_)];
                const bool changed = poolFresh_ || cursorDirty_;
                struct DirectCtx {
                    SharedMemoryBridge* bridge;
                    satellite::screen::VDisplayAuSlotHeader* hdr;
                    bool changed;
                };
                satellite::screen::VDisplayAuSlotHeader hdr{};
                hdr.orderId = order.orderId;
                hdr.frame = order.frame;
                hdr.refFrame = order.refFrame;
                hdr.captureWaitUs = newest.captureWaitUs;
                hdr.captureQpc = newest.captureQpc;
                hdr.errorStage = 1U;
                DirectCtx dctx{ctx_->bridge.get(), &hdr, changed};

                InDriverEncodeFrame ef{};
                ef.surface = newest.texture;
                ef.orderId = order.orderId;
                ef.frame = order.frame;
                ef.refFrame = order.refFrame;
                ef.kind = order.kind;
                ef.bitsPerSecond = order.bitsPerSecond;
                ef.targetBytes = order.targetBytes;
                ef.maxBytes = order.maxBytes;
                ef.captureQpc = newest.captureQpc;
                ef.captureWaitUs = newest.captureWaitUs;
                ef.directPublish = [](void* raw, std::span<const uint8_t> annexB, bool keyframe,
                                      bool hdr10, uint32_t encodeUs) noexcept {
                    auto* c = static_cast<DirectCtx*>(raw);
                    c->hdr->refFrame = keyframe ? 0U : c->hdr->refFrame;
                    c->hdr->encodeUs = encodeUs;
                    c->hdr->flags =
                        (c->changed ? satellite::screen::VDISPLAY_AU_FLAG_CHANGED : 0U) |
                        (keyframe ? satellite::screen::VDISPLAY_AU_FLAG_KEYFRAME : 0U) |
                        (hdr10 ? satellite::screen::VDISPLAY_AU_FLAG_HDR10 : 0U);
                    (void)c->bridge->publishAccessUnit(*c->hdr, annexB);
                };
                ef.directPublishCtx = &dctx;

                const InDriverEncodeResult encRes = encoder_->encode(ef);
                if (!encRes.ok) {
                    hdr.encodeUs = encRes.encodeUs;
                    hdr.errorCode = encRes.errorCode;
                    hdr.flags = satellite::screen::VDISPLAY_AU_FLAG_FAILED;
                    ctx_->bridge->publishAccessUnit(hdr, {});
                } else if (!encRes.publishedDirect) {
                    hdr.refFrame = encRes.keyframe ? 0U : order.refFrame;
                    hdr.encodeUs = encRes.encodeUs;
                    hdr.flags =
                        (changed ? satellite::screen::VDISPLAY_AU_FLAG_CHANGED : 0U) |
                        (encRes.keyframe ? satellite::screen::VDISPLAY_AU_FLAG_KEYFRAME : 0U) |
                        (encRes.hdr10 ? satellite::screen::VDISPLAY_AU_FLAG_HDR10 : 0U);
                    ctx_->bridge->publishAccessUnit(hdr, encRes.annexB);
                }
                poolFresh_ = false;
                cursorDirty_ = false;
                lastOrderId_ = order.orderId;
            }

            // Publish driver status heartbeat every ~250 ms.
            const uint64_t nowTicks = qpcTicks();
            if (ctx_->bridge && ctx_->bridge->attached() &&
                satellite::screen::qpcDeltaToUs(nowTicks, lastStatusQpc, freq) >= 250'000ULL) {
                satellite::screen::VDisplayStatusSnapshot status{};
                status.state = satellite::screen::VDISPLAY_STATE_STREAMING;
                status.activeWidth = ctx_->activeSpec.width;
                status.activeHeight = ctx_->activeSpec.height;
                status.activeRefreshHz = ctx_->activeSpec.refreshHz;
                status.activeColorSpace = ctx_->activeSpec.hdr10;
                status.activeEncoder = encoder_ ? static_cast<uint8_t>(encoder_->backend()) : 0U;
                status.bypassActive = bypassActive_.load(std::memory_order_acquire) ? 1U : 0U;
                status.realtimeGpuPrio =
                    realtimeGpuPrioActive_.load(std::memory_order_acquire) ? 1U : 0U;
                ctx_->bridge->publishStatus(status);
                lastStatusQpc = nowTicks;
            }
        }
    }

    releaseD3D11();
    if (mmcss != nullptr && revertMmcss != nullptr) (void)revertMmcss(mmcss);
    if (avrtMod != nullptr) FreeLibrary(avrtMod);
}

} // namespace satellite::vdisplay
