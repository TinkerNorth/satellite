// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/d3d11_convert.h"

#include "core/bits.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace satellite::screen::win {

namespace {

using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                      ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                      ID3DBlob**);

// Full-screen triangle vertex shader + BT.709 limited-range NV12 Y/UV pixel shaders.
// Every colour, PQ EOTF, gamut matrix, tonemap knee, rotation, and cursor rule mirrors
// src/core/screen/win_color_math.cpp verbatim.
constexpr const char* kConvertHlsl = R"hlsl(
cbuffer ConvertParams : register(b0)
{
    float4 gDstFit;            // fitX, fitY, fitW, fitH (pixels)
    float4 gCursorRect;        // curX, curY, curW, curH (post-rotation desktop pixels)
    float4 gDesktopAndTonemap; // desktopW, desktopH, sdrWhiteNits, peakNits
    uint4  gFlags;             // rotation (0..3), colorSpace (0..2), cursorKind (0..3), reserved
    float4 gDstSize;           // 1/dstW, 1/dstH, dstW, dstH
};

Texture2D<float4> gDesktop : register(t0);
Texture2D<float4> gCursor  : register(t1);
SamplerState gLinearClamp  : register(s0);

struct VsOut
{
    float4 pos : SV_Position;
};

VsOut VS_FullScreen(uint vertexId : SV_VertexID)
{
    VsOut o;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float pqToLinearNits(float pq)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float v = saturate(pq);
    if (v <= 0.0) return 0.0;
    float p = pow(v, 1.0 / m2);
    float num = max(p - c1, 0.0);
    float den = max(c2 - c3 * p, 1e-6);
    return pow(num / den, 1.0 / m1) * 10000.0;
}

float3 bt2020ToBt709Linear(float3 c)
{
    float r =  1.6604910 * c.r - 0.5876411 * c.g - 0.0728499 * c.b;
    float g = -0.1245505 * c.r + 1.1328999 * c.g - 0.0083494 * c.b;
    float b = -0.0181508 * c.r - 0.1005789 * c.g + 1.1187297 * c.b;
    return max(float3(r, g, b), 0.0);
}

float linearToSrgbChannel(float x)
{
    float c = saturate(x);
    return (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
}

float3 tonemapHdrNitsToSdr(float3 linearBt709Nits)
{
    float white = max(gDesktopAndTonemap.z, 1.0);
    float maxRel = max(gDesktopAndTonemap.w / white, 1.0);
    float3 rel = max(linearBt709Nits, 0.0) / white;
    float lum = dot(rel, float3(0.2126, 0.7152, 0.0722));
    if (lum <= 1e-6) return float3(0.0, 0.0, 0.0);
    const float knee = 0.75;
    const float headroom = 0.25;
    float mapped = lum;
    if (lum > knee)
    {
        float t = (lum - knee) / headroom;
        float tMax = max((maxRel - knee) / headroom, 1.0);
        float shoulder = (t * (1.0 + t / (tMax * tMax))) / (1.0 + t);
        mapped = knee + headroom * saturate(shoulder);
    }
    float3 scaled = rel * (mapped / lum);
    return float3(
        linearToSrgbChannel(scaled.r),
        linearToSrgbChannel(scaled.g),
        linearToSrgbChannel(scaled.b));
}

float2 mapDesktopToSourceUv(float2 deskUv, uint rotation)
{
    if (rotation == 1u) return float2(deskUv.y, 1.0 - deskUv.x);
    if (rotation == 2u) return float2(1.0 - deskUv.x, 1.0 - deskUv.y);
    if (rotation == 3u) return float2(1.0 - deskUv.y, deskUv.x);
    return deskUv;
}

float3 sampleSdrRgbAtDstPixel(float2 dstPos)
{
    if (dstPos.x < gDstFit.x || dstPos.x >= gDstFit.x + gDstFit.z ||
        dstPos.y < gDstFit.y || dstPos.y >= gDstFit.y + gDstFit.w)
    {
        return float3(0.0, 0.0, 0.0);
    }

    float2 deskUv = (dstPos - gDstFit.xy) / gDstFit.zw;
    float2 srcUv = mapDesktopToSourceUv(deskUv, gFlags.x);
    float3 raw = gDesktop.SampleLevel(gLinearClamp, srcUv, 0.0).rgb;

    float3 rgb;
    if (gFlags.y == 1u)
    {
        float3 nits2020 = float3(pqToLinearNits(raw.r), pqToLinearNits(raw.g), pqToLinearNits(raw.b));
        rgb = tonemapHdrNitsToSdr(bt2020ToBt709Linear(nits2020));
    }
    else if (gFlags.y == 2u)
    {
        rgb = tonemapHdrNitsToSdr(max(raw, 0.0) * 80.0);
    }
    else
    {
        rgb = saturate(raw);
    }

    if (gFlags.z != 0u)
    {
        float2 deskPx = deskUv * gDesktopAndTonemap.xy;
        float2 local = deskPx - gCursorRect.xy;
        if (local.x >= 0.0 && local.x < gCursorRect.z &&
            local.y >= 0.0 && local.y < gCursorRect.w)
        {
            int2 ci = int2(floor(local));
            float4 cur = gCursor.Load(int3(ci, 0));
            if (gFlags.z == 1u)
            {
                rgb = lerp(rgb, cur.rgb, cur.a);
            }
            else if (gFlags.z == 2u)
            {
                if (cur.a < 0.5)
                {
                    rgb = cur.rgb;
                }
                else
                {
                    uint3 bi = uint3(round(saturate(rgb) * 255.0));
                    uint3 ci3 = uint3(round(saturate(cur.rgb) * 255.0));
                    rgb = float3(bi ^ ci3) / 255.0;
                }
            }
            else if (gFlags.z == 3u)
            {
                uint3 bi = uint3(round(saturate(rgb) * 255.0));
                uint andM = (cur.r > 0.5) ? 255u : 0u;
                uint xorM = (cur.g > 0.5) ? 255u : 0u;
                rgb = float3((bi & andM) ^ xorM) / 255.0;
            }
        }
    }

    return rgb;
}

float4 PS_Y(VsOut input) : SV_Target
{
    float3 rgb = sampleSdrRgbAtDstPixel(input.pos.xy);
    float y = (16.0 + 219.0 * dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 255.0;
    return float4(clamp(y, 16.0 / 255.0, 235.0 / 255.0), 0.0, 0.0, 1.0);
}

float4 PS_UV(VsOut input) : SV_Target
{
    float xc = floor(input.pos.x) * 2.0;
    float y0 = floor(input.pos.y) * 2.0;
    float xl = max(xc - 1.0, 0.0);
    float xr = min(xc + 1.0, gDstSize.z - 1.0);
    float y1 = min(y0 + 1.0, gDstSize.w - 1.0);

    float3 t0 = sampleSdrRgbAtDstPixel(float2(xl + 0.5, y0 + 0.5));
    float3 t1 = sampleSdrRgbAtDstPixel(float2(xc + 0.5, y0 + 0.5));
    float3 t2 = sampleSdrRgbAtDstPixel(float2(xr + 0.5, y0 + 0.5));
    float3 b0 = sampleSdrRgbAtDstPixel(float2(xl + 0.5, y1 + 0.5));
    float3 b1 = sampleSdrRgbAtDstPixel(float2(xc + 0.5, y1 + 0.5));
    float3 b2 = sampleSdrRgbAtDstPixel(float2(xr + 0.5, y1 + 0.5));
    float3 avg = 0.125 * (t0 + t2 + b0 + b2) + 0.25 * (t1 + b1);

    float cb = (128.0 + 224.0 * dot(avg, float3(-0.114572106, -0.385427894, 0.5))) / 255.0;
    float cr = (128.0 + 224.0 * dot(avg, float3(0.5, -0.454152908, -0.045847092))) / 255.0;
    return float4(clamp(cb, 16.0 / 255.0, 240.0 / 255.0),
                  clamp(cr, 16.0 / 255.0, 240.0 / 255.0), 0.0, 1.0);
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
    float r = 0.6274040 * c.r + 0.3292820 * c.g + 0.0433136 * c.b;
    float g = 0.0690970 * c.r + 0.9195400 * c.g + 0.0113612 * c.b;
    float b = 0.0163916 * c.r + 0.0880132 * c.g + 0.8955950 * c.b;
    return max(float3(r, g, b), 0.0);
}

float srgbToLinearChannel(float x)
{
    float c = saturate(x);
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}

float3 samplePqBt2020AtDstPixel(float2 dstPos)
{
    if (dstPos.x < gDstFit.x || dstPos.x >= gDstFit.x + gDstFit.z ||
        dstPos.y < gDstFit.y || dstPos.y >= gDstFit.y + gDstFit.w)
    {
        return float3(0.0, 0.0, 0.0);
    }

    float2 deskUv = (dstPos - gDstFit.xy) / gDstFit.zw;
    float2 srcUv = mapDesktopToSourceUv(deskUv, gFlags.x);
    float3 raw = gDesktop.SampleLevel(gLinearClamp, srcUv, 0.0).rgb;

    float3 pq;
    if (gFlags.y == 1u)
    {
        pq = saturate(raw);
    }
    else if (gFlags.y == 2u)
    {
        float3 nits709 = max(raw, 0.0) * 80.0;
        float3 nits2020 = bt709ToBt2020Linear(nits709);
        pq = float3(linearNitsToPq(nits2020.r),
                    linearNitsToPq(nits2020.g),
                    linearNitsToPq(nits2020.b));
    }
    else
    {
        float white = max(gDesktopAndTonemap.z, 80.0);
        float3 lin709 = float3(srgbToLinearChannel(raw.r),
                               srgbToLinearChannel(raw.g),
                               srgbToLinearChannel(raw.b)) * white;
        float3 nits2020 = bt709ToBt2020Linear(lin709);
        pq = float3(linearNitsToPq(nits2020.r),
                    linearNitsToPq(nits2020.g),
                    linearNitsToPq(nits2020.b));
    }

    if (gFlags.z != 0u)
    {
        float2 deskPx = deskUv * gDesktopAndTonemap.xy;
        float2 local = deskPx - gCursorRect.xy;
        if (local.x >= 0.0 && local.x < gCursorRect.z &&
            local.y >= 0.0 && local.y < gCursorRect.w)
        {
            int2 ci = int2(floor(local));
            float4 cur = gCursor.Load(int3(ci, 0));
            float white = max(gDesktopAndTonemap.z, 80.0);
            float3 curLin = float3(srgbToLinearChannel(cur.r),
                                   srgbToLinearChannel(cur.g),
                                   srgbToLinearChannel(cur.b)) * white;
            float3 cur2020 = bt709ToBt2020Linear(curLin);
            float3 curPq = float3(linearNitsToPq(cur2020.r),
                                  linearNitsToPq(cur2020.g),
                                  linearNitsToPq(cur2020.b));
            if (gFlags.z == 1u)
            {
                pq = lerp(pq, curPq, cur.a);
            }
            else if (gFlags.z == 2u)
            {
                pq = (cur.a < 0.5) ? curPq : (1.0 - pq);
            }
            else if (gFlags.z == 3u)
            {
                bool andOn = cur.r > 0.5;
                bool xorOn = cur.g > 0.5;
                if (!andOn && !xorOn) pq = float3(0.0, 0.0, 0.0);
                else if (!andOn && xorOn) pq = curPq;
                else if (andOn && xorOn) pq = 1.0 - pq;
            }
        }
    }

    return pq;
}

float4 PS_Y_P010(VsOut input) : SV_Target
{
    float3 pq = samplePqBt2020AtDstPixel(input.pos.xy);
    float y10 = clamp(round(64.0 + 876.0 * dot(pq, float3(0.2627, 0.6780, 0.0593))), 64.0, 940.0);
    return float4((y10 * 64.0) / 65535.0, 0.0, 0.0, 1.0);
}

float4 PS_UV_P010(VsOut input) : SV_Target
{
    float xc = floor(input.pos.x) * 2.0;
    float y0 = floor(input.pos.y) * 2.0;
    float xl = max(xc - 1.0, 0.0);
    float xr = min(xc + 1.0, gDstSize.z - 1.0);
    float y1 = min(y0 + 1.0, gDstSize.w - 1.0);

    float3 t0 = samplePqBt2020AtDstPixel(float2(xl + 0.5, y0 + 0.5));
    float3 t1 = samplePqBt2020AtDstPixel(float2(xc + 0.5, y0 + 0.5));
    float3 t2 = samplePqBt2020AtDstPixel(float2(xr + 0.5, y0 + 0.5));
    float3 b0 = samplePqBt2020AtDstPixel(float2(xl + 0.5, y1 + 0.5));
    float3 b1 = samplePqBt2020AtDstPixel(float2(xc + 0.5, y1 + 0.5));
    float3 b2 = samplePqBt2020AtDstPixel(float2(xr + 0.5, y1 + 0.5));
    float3 avg = 0.125 * (t0 + t2 + b0 + b2) + 0.25 * (t1 + b1);

    float cb10 = clamp(round(512.0 + 896.0 * dot(avg, float3(-0.139630062, -0.360369938, 0.5))),
                       64.0, 960.0);
    float cr10 = clamp(round(512.0 + 896.0 * dot(avg, float3(0.5, -0.459785705, -0.040214295))),
                       64.0, 960.0);
    return float4((cb10 * 64.0) / 65535.0, (cr10 * 64.0) / 65535.0, 0.0, 1.0);
}
)hlsl";

struct alignas(16) ConvertCb {
    float dstFit[4]{};
    float cursorRect[4]{};
    float desktopAndTonemap[4]{};
    uint32_t flags[4]{};
    float dstSize[4]{};
};
static_assert(sizeof(ConvertCb) % 16U == 0U);

bool compileShaderEntry(D3DCompileFn compileFn, const char* entry, const char* target,
                        std::vector<uint8_t>& outBytecode, std::string& errorDetail,
                        int64_t& errorCode) {
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errors;
    const HRESULT hr =
        compileFn(kConvertHlsl, std::strlen(kConvertHlsl), "convert_nv12.hlsl", nullptr, nullptr,
                  entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.put(), errors.put());
    if (SUCCEEDED(hr) && blob && blob->GetBufferPointer() != nullptr &&
        blob->GetBufferSize() > 0U) {
        const auto* data = static_cast<const uint8_t*>(blob->GetBufferPointer());
        outBytecode.assign(data, data + blob->GetBufferSize());
        return true;
    }
    errorCode = static_cast<int64_t>(hr);
    if (errors && errors->GetBufferPointer() != nullptr && errors->GetBufferSize() > 0U) {
        errorDetail.assign(static_cast<const char*>(errors->GetBufferPointer()),
                           errors->GetBufferSize());
    } else {
        errorDetail = std::string("D3DCompile(") + entry + ") failed (" + hrHex(hr) + ")";
    }
    return false;
}

bool compileAllShaders(std::vector<uint8_t>& vsBytecode, std::vector<uint8_t>& psYBytecode,
                       std::vector<uint8_t>& psUvBytecode, std::vector<uint8_t>& psYP010Bytecode,
                       std::vector<uint8_t>& psUvP010Bytecode, std::string& errorDetail,
                       int64_t& errorCode) {
    const UniqueModule compilerMod = loadSystem32Dll(L"d3dcompiler_47.dll");
    if (!compilerMod) {
        errorCode = static_cast<int64_t>(GetLastError());
        errorDetail = "d3dcompiler_47.dll could not be loaded from System32";
        return false;
    }
    const auto compileFn = procAddress<D3DCompileFn>(compilerMod.get(), "D3DCompile");
    if (compileFn == nullptr) {
        errorCode = ERROR_PROC_NOT_FOUND;
        errorDetail = "D3DCompile entry point missing from d3dcompiler_47.dll";
        return false;
    }
    return compileShaderEntry(compileFn, "VS_FullScreen", "vs_5_0", vsBytecode, errorDetail,
                              errorCode) &&
           compileShaderEntry(compileFn, "PS_Y", "ps_5_0", psYBytecode, errorDetail, errorCode) &&
           compileShaderEntry(compileFn, "PS_UV", "ps_5_0", psUvBytecode, errorDetail, errorCode) &&
           compileShaderEntry(compileFn, "PS_Y_P010", "ps_5_0", psYP010Bytecode, errorDetail,
                              errorCode) &&
           compileShaderEntry(compileFn, "PS_UV_P010", "ps_5_0", psUvP010Bytecode, errorDetail,
                              errorCode);
}

} // namespace

bool D3D11Converter::probeShaders(std::string& errorDetail, int64_t& errorCode) {
    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> psYBytecode;
    std::vector<uint8_t> psUvBytecode;
    std::vector<uint8_t> psYP010Bytecode;
    std::vector<uint8_t> psUvP010Bytecode;
    return compileAllShaders(vsBytecode, psYBytecode, psUvBytecode, psYP010Bytecode,
                             psUvP010Bytecode, errorDetail, errorCode);
}

bool D3D11Converter::initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                                uint32_t outWidth, uint32_t outHeight, std::string& errorDetail,
                                int64_t& errorCode, bool hdr10P010Output) {
    shutdown();
    if (device == nullptr || context == nullptr || outWidth < 2U || outHeight < 2U ||
        (outWidth % 2U) != 0U || (outHeight % 2U) != 0U) {
        errorDetail = "invalid D3D11Converter dimensions or device";
        errorCode = static_cast<int64_t>(E_INVALIDARG);
        return false;
    }

    device->AddRef();
    device_.reset(device);
    context->AddRef();
    context_.reset(context);
    outWidth_ = outWidth;
    outHeight_ = outHeight;
    hdr10P010_ = hdr10P010Output;

    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> psYBytecode;
    std::vector<uint8_t> psUvBytecode;
    std::vector<uint8_t> psYP010Bytecode;
    std::vector<uint8_t> psUvP010Bytecode;
    if (!compileAllShaders(vsBytecode, psYBytecode, psUvBytecode, psYP010Bytecode, psUvP010Bytecode,
                           errorDetail, errorCode)) {
        shutdown();
        return false;
    }

    HRESULT hr =
        device_->CreateVertexShader(vsBytecode.data(), vsBytecode.size(), nullptr, vs_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateVertexShader failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }
    hr = device_->CreatePixelShader(psYBytecode.data(), psYBytecode.size(), nullptr, psY_.put());
    if (FAILED(hr)) {
        errorDetail = "CreatePixelShader(PS_Y) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }
    hr = device_->CreatePixelShader(psUvBytecode.data(), psUvBytecode.size(), nullptr, psUv_.put());
    if (FAILED(hr)) {
        errorDetail = "CreatePixelShader(PS_UV) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }
    hr = device_->CreatePixelShader(psYP010Bytecode.data(), psYP010Bytecode.size(), nullptr,
                                    psYP010_.put());
    if (FAILED(hr)) {
        errorDetail = "CreatePixelShader(PS_Y_P010) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }
    hr = device_->CreatePixelShader(psUvP010Bytecode.data(), psUvP010Bytecode.size(), nullptr,
                                    psUvP010_.put());
    if (FAILED(hr)) {
        errorDetail = "CreatePixelShader(PS_UV_P010) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{
        D3D11_FILTER_MIN_MAG_MIP_LINEAR,
        D3D11_TEXTURE_ADDRESS_CLAMP,
        D3D11_TEXTURE_ADDRESS_CLAMP,
        D3D11_TEXTURE_ADDRESS_CLAMP,
        0.0f,
        0U,
        D3D11_COMPARISON_NEVER,
        {0.0f, 0.0f, 0.0f, 0.0f},
        0.0f,
        D3D11_FLOAT32_MAX,
    };
    hr = device_->CreateSamplerState(&sampDesc, linearSampler_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateSamplerState failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(ConvertCb);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cbDesc, nullptr, constBuf_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateBuffer(ConvertCb) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        shutdown();
        return false;
    }

    cursorScratch_.reserve(size_t{256} * size_t{256} * size_t{4});
    if (!createOutputTargets(errorDetail, errorCode)) {
        shutdown();
        return false;
    }
    return true;
}

bool D3D11Converter::createOutputTargets(std::string& errorDetail, int64_t& errorCode) {
    // Prefer direct DXGI_FORMAT_NV12 (8-bit SDR) or DXGI_FORMAT_P010 (10-bit HDR10)
    // RTVs for zero-copy GPU submission into NVENC, AMF, oneVPL, and Hardware MFT.
    const DXGI_FORMAT packedFmt = hdr10P010_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    const DXGI_FORMAT yRtvFmt = hdr10P010_ ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT uvRtvFmt = hdr10P010_ ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

    D3D11_TEXTURE2D_DESC nv12Desc{};
    nv12Desc.Width = outWidth_;
    nv12Desc.Height = outHeight_;
    nv12Desc.MipLevels = 1U;
    nv12Desc.ArraySize = 1U;
    nv12Desc.Format = packedFmt;
    nv12Desc.SampleDesc.Count = 1U;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> nv12;
    HRESULT hr = device_->CreateTexture2D(&nv12Desc, nullptr, nv12.put());
    if (SUCCEEDED(hr) && nv12) {
        D3D11_RENDER_TARGET_VIEW_DESC yDesc{};
        yDesc.Format = yRtvFmt;
        yDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        D3D11_RENDER_TARGET_VIEW_DESC uvDesc{};
        uvDesc.Format = uvRtvFmt;
        uvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        ComPtr<ID3D11RenderTargetView> rtvY;
        ComPtr<ID3D11RenderTargetView> rtvUv;
        const HRESULT hrY = device_->CreateRenderTargetView(nv12.get(), &yDesc, rtvY.put());
        const HRESULT hrUv = device_->CreateRenderTargetView(nv12.get(), &uvDesc, rtvUv.put());
        if (SUCCEEDED(hrY) && SUCCEEDED(hrUv) && rtvY && rtvUv) {
            nv12Tex_ = std::move(nv12);
            rtvY_ = std::move(rtvY);
            rtvUv_ = std::move(rtvUv);
            usingNv12_ = true;
            return true;
        }
    }

    // Fallback when a software renderer or driver rejects packed NV12/P010 RTVs:
    // split R8 + R8G8 (SDR) or R16 + R16G16 (HDR10 P010).
    D3D11_TEXTURE2D_DESC yTexDesc{};
    yTexDesc.Width = outWidth_;
    yTexDesc.Height = outHeight_;
    yTexDesc.MipLevels = 1U;
    yTexDesc.ArraySize = 1U;
    yTexDesc.Format = yRtvFmt;
    yTexDesc.SampleDesc.Count = 1U;
    yTexDesc.Usage = D3D11_USAGE_DEFAULT;
    yTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

    hr = device_->CreateTexture2D(&yTexDesc, nullptr, splitYTex_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateTexture2D(split Y) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC uvTexDesc = yTexDesc;
    uvTexDesc.Width = outWidth_ / 2U;
    uvTexDesc.Height = outHeight_ / 2U;
    uvTexDesc.Format = uvRtvFmt;
    hr = device_->CreateTexture2D(&uvTexDesc, nullptr, splitUvTex_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateTexture2D(split UV) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    hr = device_->CreateRenderTargetView(splitYTex_.get(), nullptr, rtvY_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateRenderTargetView(Y) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    hr = device_->CreateRenderTargetView(splitUvTex_.get(), nullptr, rtvUv_.put());
    if (FAILED(hr)) {
        errorDetail = "CreateRenderTargetView(UV) failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    usingNv12_ = false;
    return true;
}

bool D3D11Converter::updateCursorShape(CursorShapeKind kind, uint32_t width, uint32_t height,
                                       uint32_t pitch, std::span<const uint8_t> shapeBytes) {
    if (!device_ || !context_ || kind == CursorShapeKind::None || width == 0U || height == 0U) {
        return false;
    }
    const uint32_t logicalH = kind == CursorShapeKind::Monochrome ? height / 2U : height;
    if (logicalH == 0U) return false;

    const size_t bgraBytes = static_cast<size_t>(width) * logicalH * 4U;
    cursorScratch_.assign(bgraBytes, 0U);

    if (kind == CursorShapeKind::Monochrome) {
        const uint32_t minPitch = (width + 7U) / 8U;
        if (pitch < minPitch) return false;
        const size_t halfBytes = static_cast<size_t>(pitch) * logicalH;
        if (shapeBytes.size() < halfBytes * 2U) return false;
        for (uint32_t y = 0; y < logicalH; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const size_t byteOffset = static_cast<size_t>(y) * pitch + (x / 8U);
                const uint32_t bitShift = 7U - (x % 8U);
                const uint8_t andBit =
                    bits::lowByte((bits::u32(shapeBytes[byteOffset]) >> bitShift) & 1U);
                const uint8_t xorBit =
                    bits::lowByte((bits::u32(shapeBytes[halfBytes + byteOffset]) >> bitShift) & 1U);
                const size_t dst = (static_cast<size_t>(y) * width + x) * 4U;
                // Stored in BGRA8: R = AND mask, G = XOR mask (read as cur.r, cur.g in HLSL).
                cursorScratch_[dst + 0U] = 0U;
                cursorScratch_[dst + 1U] = xorBit != 0U ? 255U : 0U;
                cursorScratch_[dst + 2U] = andBit != 0U ? 255U : 0U;
                cursorScratch_[dst + 3U] = 255U;
            }
        }
    } else {
        if (width > UINT32_MAX / 4U || pitch < width * 4U) return false;
        if (shapeBytes.size() < static_cast<size_t>(pitch) * logicalH) return false;
        const size_t rowBytes = static_cast<size_t>(width) * 4U;
        for (uint32_t y = 0; y < logicalH; y++) {
            std::memcpy(cursorScratch_.data() + static_cast<size_t>(y) * rowBytes,
                        shapeBytes.data() + static_cast<size_t>(y) * pitch, rowBytes);
        }
    }

    if (!cursorTex_ || width > cursorTexW_ || logicalH > cursorTexH_) {
        const uint32_t allocW = std::max(width, 256U);
        const uint32_t allocH = std::max(logicalH, 256U);
        cursorTex_.reset();
        cursorSrv_.reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = allocW;
        desc.Height = allocH;
        desc.MipLevels = 1U;
        desc.ArraySize = 1U;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, cursorTex_.put()))) return false;
        if (FAILED(
                device_->CreateShaderResourceView(cursorTex_.get(), nullptr, cursorSrv_.put()))) {
            cursorTex_.reset();
            return false;
        }
        cursorTexW_ = allocW;
        cursorTexH_ = allocH;
    }

    D3D11_BOX box{};
    box.left = 0U;
    box.top = 0U;
    box.front = 0U;
    box.right = width;
    box.bottom = logicalH;
    box.back = 1U;
    context_->UpdateSubresource(cursorTex_.get(), 0U, &box, cursorScratch_.data(), width * 4U, 0U);
    return true;
}

bool D3D11Converter::ensureSourceSrv(ID3D11Texture2D* sourceTexture) {
    if (sourceTexture == nullptr) return false;
    if (sourceTexture == cachedSrcTex_ && cachedSrcSrv_) return true;
    cachedSrcSrv_.reset();
    cachedSrcTex_ = nullptr;
    if (FAILED(device_->CreateShaderResourceView(sourceTexture, nullptr, cachedSrcSrv_.put()))) {
        return false;
    }
    cachedSrcTex_ = sourceTexture;
    return true;
}

bool D3D11Converter::convert(const ConvertRequest& request) {
    if (!device_ || !context_ || !vs_ || !psY_ || !psUv_ || !rtvY_ || !rtvUv_) return false;
    if (!ensureSourceSrv(request.sourceTexture)) return false;

    const FitRect fit = computeFitRect(request.sourceWidth, request.sourceHeight, request.rotation,
                                       outWidth_, outHeight_);
    const bool swapped = request.rotation == DisplayRotation::Rotate90 ||
                         request.rotation == DisplayRotation::Rotate270;
    const uint32_t desktopW = swapped ? request.sourceHeight : request.sourceWidth;
    const uint32_t desktopH = swapped ? request.sourceWidth : request.sourceHeight;
    const bool drawCursor = request.cursor.visible &&
                            request.cursor.kind != CursorShapeKind::None && cursorSrv_ &&
                            request.cursor.width > 0U && request.cursor.height > 0U;

    ConvertCb cb{};
    cb.dstFit[0] = static_cast<float>(fit.x);
    cb.dstFit[1] = static_cast<float>(fit.y);
    cb.dstFit[2] = static_cast<float>(fit.width);
    cb.dstFit[3] = static_cast<float>(fit.height);
    cb.cursorRect[0] = static_cast<float>(request.cursor.x);
    cb.cursorRect[1] = static_cast<float>(request.cursor.y);
    cb.cursorRect[2] = static_cast<float>(request.cursor.width);
    cb.cursorRect[3] = static_cast<float>(request.cursor.height);
    cb.desktopAndTonemap[0] = static_cast<float>(desktopW);
    cb.desktopAndTonemap[1] = static_cast<float>(desktopH);
    cb.desktopAndTonemap[2] = request.sdrWhiteNits;
    cb.desktopAndTonemap[3] = request.peakNits;
    cb.flags[0] = static_cast<uint32_t>(request.rotation);
    cb.flags[1] = static_cast<uint32_t>(request.colorSpace);
    cb.flags[2] = drawCursor ? static_cast<uint32_t>(request.cursor.kind) : 0U;
    cb.flags[3] = 0U;
    cb.dstSize[0] = 1.0f / static_cast<float>(outWidth_);
    cb.dstSize[1] = 1.0f / static_cast<float>(outHeight_);
    cb.dstSize[2] = static_cast<float>(outWidth_);
    cb.dstSize[3] = static_cast<float>(outHeight_);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(constBuf_.get(), 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped))) {
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    context_->Unmap(constBuf_.get(), 0U);

    ID3D11ShaderResourceView* srvs[2] = {cachedSrcSrv_.get(),
                                         drawCursor ? cursorSrv_.get() : nullptr};
    ID3D11SamplerState* samplers[1] = {linearSampler_.get()};
    ID3D11Buffer* cbs[1] = {constBuf_.get()};

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.get(), nullptr, 0U);
    context_->PSSetConstantBuffers(0U, 1U, cbs);
    context_->PSSetShaderResources(0U, 2U, srvs);
    context_->PSSetSamplers(0U, 1U, samplers);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
    context_->OMSetDepthStencilState(nullptr, 0U);
    context_->RSSetState(nullptr);

    // Pass 1: Y plane (full resolution).
    D3D11_VIEWPORT vpY{};
    vpY.Width = static_cast<float>(outWidth_);
    vpY.Height = static_cast<float>(outHeight_);
    vpY.MaxDepth = 1.0f;
    ID3D11RenderTargetView* rtY = rtvY_.get();
    context_->RSSetViewports(1U, &vpY);
    context_->OMSetRenderTargets(1U, &rtY, nullptr);
    context_->PSSetShader(hdr10P010_ ? psYP010_.get() : psY_.get(), nullptr, 0U);
    context_->Draw(3U, 0U);

    // Pass 2: UV plane (half width, half height).
    const uint32_t uvWidth = outWidth_ / 2U;
    const uint32_t uvHeight = outHeight_ / 2U;
    D3D11_VIEWPORT vpUv{};
    vpUv.Width = static_cast<float>(uvWidth);
    vpUv.Height = static_cast<float>(uvHeight);
    vpUv.MaxDepth = 1.0f;
    ID3D11RenderTargetView* rtUv = rtvUv_.get();
    context_->RSSetViewports(1U, &vpUv);
    context_->OMSetRenderTargets(1U, &rtUv, nullptr);
    context_->PSSetShader(hdr10P010_ ? psUvP010_.get() : psUv_.get(), nullptr, 0U);
    context_->Draw(3U, 0U);

    // Unbind render targets and SRVs so downstream encoders can map the surface cleanly.
    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
    context_->OMSetRenderTargets(1U, &nullRtv, nullptr);
    context_->PSSetShaderResources(0U, 2U, nullSrvs);
    return true;
}

void D3D11Converter::shutdown() noexcept {
    cachedSrcSrv_.reset();
    cachedSrcTex_ = nullptr;
    cursorSrv_.reset();
    cursorTex_.reset();
    cursorTexW_ = 0U;
    cursorTexH_ = 0U;
    rtvY_.reset();
    rtvUv_.reset();
    nv12Tex_.reset();
    splitYTex_.reset();
    splitUvTex_.reset();
    constBuf_.reset();
    linearSampler_.reset();
    psUvP010_.reset();
    psYP010_.reset();
    psUv_.reset();
    psY_.reset();
    vs_.reset();
    context_.reset();
    device_.reset();
    usingNv12_ = false;
    hdr10P010_ = false;
    outWidth_ = 0U;
    outHeight_ = 0U;
}

} // namespace satellite::screen::win

#endif
