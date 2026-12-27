// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows Media Foundation video encoder supporting both Hardware MFTs (Qualcomm Adreno
// ARM64 and universal D3D11 hardware encoders via IMFDXGIDeviceManager) and the built-in
// Windows Software H.264 MFT (CLSID_CMSH264EncoderMFT) fallback. Dynamically loads
// mfplat.dll strictly from System32 with zero third-party dependencies.
#pragma once

#ifdef _WIN32

#include "core/screen/bitrate_reconfig.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_video_encoder.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>

#include <cstdint>
#include <vector>

namespace satellite::screen::win {

WinEncoderProbeResult probeMftHardwareEncoder(const WinAdapterInfo& adapter, ID3D11Device* device);
WinEncoderProbeResult probeMftSoftwareEncoder();

class MftEncoder final : public IWinVideoEncoder {
  public:
    explicit MftEncoder(bool hardwareMode) noexcept : hardwareMode_(hardwareMode) {}
    ~MftEncoder() override { shutdown(); }
    MftEncoder(const MftEncoder&) = delete;
    MftEncoder& operator=(const MftEncoder&) = delete;

    WinEncoderBackend backend() const noexcept override {
        return hardwareMode_ ? WinEncoderBackend::MftHardware : WinEncoderBackend::MftSoftware;
    }
    bool isHdr10() const noexcept override { return hdr10_; }
    bool initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                    int64_t& errorCode) override;
    WinEncodeOutput encode(const WinEncodeInput& in) override;
    void shutdown() noexcept override;

    struct MfApi;
    class AsyncEventPump;

  private:
    bool configureCodecApi(uint64_t bitsPerSecond, uint32_t fps);
    bool configureTypes(std::string& errorDetail, int64_t& errorCode);
    bool ensureStagingTextures(ID3D11Texture2D* nv12Tex, ID3D11Texture2D* splitYTex,
                               ID3D11Texture2D* splitUvTex);
    bool copyNv12ToCpuBuffer(ID3D11Texture2D* nv12Tex, ID3D11Texture2D* splitYTex,
                             ID3D11Texture2D* splitUvTex, IMFMediaBuffer* buffer);
    WinEncodeOutput encodeSync(IMFSample* inputSample);
    WinEncodeOutput encodeAsync(IMFSample* inputSample);

    bool hardwareMode_ = false;
    bool mfStarted_ = false;
    bool comInitialized_ = false;
    bool isAsync_ = false;
    bool outputProvidedByMft_ = false;
    DWORD inputStreamId_ = 0;
    DWORD outputStreamId_ = 0;

    UniqueModule mfplatMod_;
    MfApi* api_ = nullptr;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFMediaEventGenerator> eventGen_;
    AsyncEventPump* asyncPump_ = nullptr;
    ComPtr<ICodecAPI> codecApi_;
    ComPtr<IMFMediaBuffer> reusableCpuBuf_;
    ComPtr<IMFSample> reusableInputSample_;
    ID3D11Texture2D* cachedDxgiTex_ = nullptr;
    ComPtr<IMFMediaBuffer> cachedDxgiBuf_;
    ComPtr<IMFSample> reusableOutputSample_;
    ComPtr<IMFMediaBuffer> reusableOutputBuf_;

    ComPtr<ID3D11Texture2D> stagingNv12_;
    ComPtr<ID3D11Texture2D> stagingY_;
    ComPtr<ID3D11Texture2D> stagingUv_;
    uint32_t stagingW_ = 0;
    uint32_t stagingH_ = 0;

    VideoCodec codec_ = VideoCodec::H264;
    bool hdr10_ = false;
    Hdr10MasteringMetadata hdr10Metadata_{};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t currentBitrate_ = 0;
    BitrateReconfigGate bitrateGate_;
    uint64_t frameIndex_ = 0;
    bool needFirstKeyframe_ = true;
    bool hasUploadedCpuFrame_ = false;

    std::vector<uint8_t> rawOutBuf_;
    std::vector<uint8_t> sanitizedBuf_;
};

} // namespace satellite::screen::win

#endif
