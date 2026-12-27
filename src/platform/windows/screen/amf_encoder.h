// SPDX-License-Identifier: LGPL-3.0-or-later

// Direct AMD AMF hardware encoder over D3D11 NV12 surfaces using amfrt64.dll loaded
// strictly from System32 and the vendored MIT AMF SDK headers.
#pragma once

#ifdef _WIN32

#include "core/screen/bitrate_reconfig.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <amf/core/Context.h>
#include <amf/core/Factory.h>
#include <amf/components/Component.h>

#include <array>
#include <cstdint>
#include <vector>

namespace satellite::screen::win {

WinEncoderProbeResult probeAmfEncoder(const WinAdapterInfo& adapter, ID3D11Device* device);

class AmfEncoder final : public IWinVideoEncoder {
  public:
    AmfEncoder() = default;
    ~AmfEncoder() override { shutdown(); }
    AmfEncoder(const AmfEncoder&) = delete;
    AmfEncoder& operator=(const AmfEncoder&) = delete;

    WinEncoderBackend backend() const noexcept override { return WinEncoderBackend::Amf; }
    uint32_t maxReferenceDistance() const noexcept override { return ltrEnabled_ ? 16U : 1U; }
    bool isHdr10() const noexcept override { return hdr10_; }
    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override;
    WinEncodeOutput encode(const WinEncodeInput& in) override;
    void shutdown() noexcept override;

  private:
    struct LtrSlot {
        bool valid = false;
        uint32_t frame = 0U;
    };
    static constexpr size_t MAX_AMF_LTR_SLOTS = 2U;

    bool applyDynamicBitrate(uint64_t bitsPerSecond, uint32_t maxFrameBytes);
    int findLtrSlotForFrame(uint32_t refFrame) const noexcept;

    UniqueModule amfMod_;
    amf::AMFFactory* factory_ = nullptr;
    amf::AMFContextPtr context_;
    amf::AMFComponentPtr component_;
    amf::AMFSurfacePtr lastSurface_;
    ID3D11Texture2D* lastSurfaceTex_ = nullptr;

    ComPtr<ID3D11Device> device_;
    VideoCodec codec_ = VideoCodec::H264;
    bool hdr10_ = false;
    Hdr10MasteringMetadata hdr10Metadata_{};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t currentBitrate_ = 0;
    uint32_t currentMaxBytes_ = 0;
    BitrateReconfigGate bitrateGate_;
    uint64_t frameIndex_ = 0;
    bool ltrEnabled_ = false;
    uint32_t nextLtrSlot_ = 0U;
    uint32_t framesSinceLtrMark_ = 0U;
    std::array<LtrSlot, MAX_AMF_LTR_SLOTS> ltrSlots_{};
    bool needFirstKeyframe_ = true;

    std::vector<uint8_t> sanitizedBuf_;
};

} // namespace satellite::screen::win

#endif
