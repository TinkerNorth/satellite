// SPDX-License-Identifier: LGPL-3.0-or-later

// Direct NVIDIA NVENC hardware encoder over D3D11 NV12 surfaces using nvEncodeAPI64.dll
// loaded strictly from System32 and the vendored MIT nvEncodeAPI.h (API 11.1).
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <nvenc/nvEncodeAPI.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace satellite::screen::win {

WinEncoderProbeResult probeNvencEncoder(const WinAdapterInfo& adapter, ID3D11Device* device);

class NvencEncoder final : public IWinVideoEncoder {
  public:
    NvencEncoder() noexcept { std::memset(&encodeConfig_, 0, sizeof(encodeConfig_)); }
    ~NvencEncoder() override { shutdown(); }
    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    WinEncoderBackend backend() const noexcept override { return WinEncoderBackend::Nvenc; }
    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override;
    WinEncodeOutput encode(const WinEncodeInput& in) override;
    void shutdown() noexcept override;

  private:
    bool reconfigureBitrate(uint64_t bitsPerSecond, uint32_t maxFrameBytes);
    bool ensureRegisteredSurface(ID3D11Texture2D* texture, std::string& errorDetail,
                                 int64_t& errorCode);
    void unregisterSurface() noexcept;

    UniqueModule nvencMod_;
    NV_ENCODE_API_FUNCTION_LIST api_{};
    void* encoder_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstreamBuf_ = nullptr;
    ID3D11Texture2D* registeredTex_ = nullptr;
    NV_ENC_REGISTERED_PTR registeredHandle_ = nullptr;

    ComPtr<ID3D11Device> device_;
    VideoCodec codec_ = VideoCodec::H264;
    GUID encodeGuid_{};
    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_CONFIG encodeConfig_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t currentBitrate_ = 0;
    uint32_t currentMaxBytes_ = 0;
    uint64_t frameIndex_ = 0;
    bool supportsDynBitrate_ = false;
    bool needFirstKeyframe_ = true;

    std::vector<uint8_t> sanitizedBuf_;
};

} // namespace satellite::screen::win

#endif
