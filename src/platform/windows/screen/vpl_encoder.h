// SPDX-License-Identifier: LGPL-3.0-or-later

// Direct Intel Quick Sync / oneVPL hardware encoder over D3D11 NV12 surfaces.
// Locates Intel's signed runtime DLL strictly through the graphics driver's Windows
// DriverStore registration (cfgmgr32.dll + win_vpl_lookup) without touching PATH or CWD,
// binds to the exact DXGI adapter LUID, and uses the vendored MIT oneVPL C headers.
#pragma once

#ifdef _WIN32

#include "core/screen/bitrate_reconfig.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <vpl/mfxstructures.h>
#include <vpl/mfxvideo.h>

#include <array>
#include <cstdint>
#include <vector>

namespace satellite::screen::win {

WinEncoderProbeResult probeVplEncoder(const WinAdapterInfo& adapter, ID3D11Device* device);

class VplEncoder final : public IWinVideoEncoder {
  public:
    VplEncoder() = default;
    ~VplEncoder() override { shutdown(); }
    VplEncoder(const VplEncoder&) = delete;
    VplEncoder& operator=(const VplEncoder&) = delete;

    WinEncoderBackend backend() const noexcept override { return WinEncoderBackend::OneVpl; }
    uint32_t maxReferenceDistance() const noexcept override { return ltrEnabled_ ? 16U : 1U; }
    bool isHdr10() const noexcept override { return hdr10_; }
    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override;
    WinEncodeOutput encode(const WinEncodeInput& in) override;
    void shutdown() noexcept override;

    struct RuntimeApi;

  private:
    struct LtrEntry {
        bool valid = false;
        uint32_t frame = 0U;
        uint32_t frameOrder = 0U;
    };
    static constexpr size_t MAX_VPL_LTR_ENTRIES = 3U;

    bool applyDynamicBitrate(uint64_t bitsPerSecond);
    int findLtrEntryForFrame(uint32_t refFrame) const noexcept;

    UniqueModule runtimeMod_;
    RuntimeApi* api_ = nullptr;
    mfxSession session_ = nullptr;
    bool encoderInitialized_ = false;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> alignedNv12Tex_;
    bool hasAlignedFrame_ = false;

    mfxFrameAllocator allocator_{};
    mfxVideoParam params_{};
    mfxExtCodingOption co1_{};
    mfxExtCodingOption2 co2_{};
    mfxExtCodingOption3 co3_{};
    mfxExtVideoSignalInfo vsi_{};
    mfxExtMasteringDisplayColourVolume mdcv_{};
    mfxExtContentLightLevelInfo clli_{};
    mfxExtBuffer* extBufs_[6]{};

    VideoCodec codec_ = VideoCodec::H264;
    bool hdr10_ = false;
    Hdr10MasteringMetadata hdr10Metadata_{};
    bool ltrEnabled_ = false;
    uint32_t nextLtrSlot_ = 0U;
    uint32_t framesSinceLtrMark_ = 0U;
    std::array<LtrEntry, MAX_VPL_LTR_ENTRIES> ltrEntries_{};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t currentBitrate_ = 0;
    BitrateReconfigGate bitrateGate_;
    uint64_t frameIndex_ = 0;
    bool needFirstKeyframe_ = true;

    std::vector<uint8_t> bitstreamStorage_;
    std::vector<uint8_t> sanitizedBuf_;
    UniqueHandle busyTimer_;
};

} // namespace satellite::screen::win

#endif
