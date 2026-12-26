// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal interface implemented by every Windows video encoder backend (NVENC, AMF,
// Intel oneVPL, Media Foundation hardware MFT, and built-in Media Foundation software MFT).
#pragma once

#ifdef _WIN32

#include "core/screen/stream_params.h"
#include "core/screen/win_picture_policy.h"

#include <d3d11.h>

#include <cstdint>
#include <span>
#include <string>

namespace satellite::screen::win {

struct WinEncoderConfig {
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint64_t bitsPerSecond = 0;
    uint32_t maxFrameBytes = 0;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    // Persistent NV12 GPU surface owned by D3D11Converter (null when using split R8/R8G8 fallback).
    ID3D11Texture2D* nv12Texture = nullptr;
    ID3D11Texture2D* splitYTexture = nullptr;
    ID3D11Texture2D* splitUvTexture = nullptr;
    uint32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
    uint32_t adapterDeviceId = 0;
};

struct WinEncodeInput {
    ID3D11Texture2D* nv12Texture = nullptr;
    ID3D11Texture2D* splitYTexture = nullptr;
    ID3D11Texture2D* splitUvTexture = nullptr;
    bool forceKeyframe = false;
    bool isAgain = false;
    uint64_t bitsPerSecond = 0;
    uint32_t targetBytes = 0;
    uint32_t maxBytes = 0;
};

enum class WinEncodeStatus : uint8_t {
    Ok,
    LeftOut,
    Empty,
    Failed,
};

struct WinEncodeOutput {
    WinEncodeStatus status = WinEncodeStatus::Failed;
    // Valid until the next encode() or shutdown() call on this encoder instance.
    std::span<const uint8_t> annexB;
    int64_t errorCode = 0;
    std::string errorDetail;
};

class IWinVideoEncoder {
  public:
    virtual ~IWinVideoEncoder() = default;

    virtual WinEncoderBackend backend() const noexcept = 0;
    virtual bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                            int64_t& errorCode) = 0;
    virtual WinEncodeOutput encode(const WinEncodeInput& in) = 0;
    virtual void shutdown() noexcept = 0;
};

} // namespace satellite::screen::win

#endif
