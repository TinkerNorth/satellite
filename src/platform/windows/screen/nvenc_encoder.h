// SPDX-License-Identifier: LGPL-3.0-or-later

// Direct NVIDIA NVENC hardware encoder over D3D11 NV12 / P010 surfaces using
// nvEncodeAPI64.dll loaded strictly from System32 and the vendored MIT
// nvEncodeAPI.h (API 11.1), supporting H.264, HEVC Main, HEVC Main10 (10-bit
// P010 HDR10), 3-slot Long-Term Reference (LTR) repair frames, and high-throughput
// dual-strip split-frame encoding on multi-NVENC GPUs.
#pragma once

#ifdef _WIN32

#include "core/screen/bitrate_reconfig.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <nvenc/nvEncodeAPI.h>

#include <array>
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
    uint32_t maxReferenceDistance() const noexcept override { return ltrEnabled_ ? 32U : 1U; }
    bool isHdr10() const noexcept override { return hdr10_; }
    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override;
    WinEncodeOutput encode(const WinEncodeInput& in) override;
    void shutdown() noexcept override;

  private:
    struct LtrSlot {
        bool valid = false;
        uint32_t frame = 0U;
        uint64_t timestamp = 0ULL;
    };

    static constexpr size_t MAX_LTR_SLOTS = 3U;

    bool reconfigureBitrate(uint64_t bitsPerSecond, uint32_t maxFrameBytes);
    bool ensureRegisteredSurface(ID3D11Texture2D* texture, std::string& errorDetail,
                                 int64_t& errorCode);
    void unregisterSurface() noexcept;
    int findLtrSlotForFrame(uint32_t refFrame) const noexcept;

    UniqueModule nvencMod_;
    NV_ENCODE_API_FUNCTION_LIST api_{};
    void* encoder_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstreamBuf_ = nullptr;
    ID3D11Texture2D* registeredTex_ = nullptr;
    NV_ENC_REGISTERED_PTR registeredHandle_ = nullptr;

    ComPtr<ID3D11Device> device_;
    VideoCodec codec_ = VideoCodec::H264;
    bool hdr10_ = false;
    Hdr10MasteringMetadata hdr10Metadata_{};
    GUID encodeGuid_{};
    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_CONFIG encodeConfig_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t currentBitrate_ = 0;
    uint32_t currentMaxBytes_ = 0;
    BitrateReconfigGate bitrateGate_;
    uint64_t frameIndex_ = 0;
    bool supportsDynBitrate_ = false;
    bool ltrEnabled_ = false;
    uint32_t ltrSlotCount_ = 0U;
    uint32_t nextLtrSlot_ = 0U;
    uint32_t framesSinceLtrMark_ = 0U;
    std::array<LtrSlot, MAX_LTR_SLOTS> ltrSlots_{};
    bool needFirstKeyframe_ = true;

    std::vector<uint8_t> sanitizedBuf_;
};

} // namespace satellite::screen::win

#endif
