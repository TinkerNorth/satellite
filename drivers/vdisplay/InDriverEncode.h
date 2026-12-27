// SPDX-License-Identifier: LGPL-3.0-or-later

// In-driver D3D11 hardware video encoder for SatelliteVDisplay.dll.
// Encodes acquired swap-chain frames (zero-copy direct bypass OR 3-slot NV12/P010
// GPU pool) inside Session 0 WUDFHost using System32-only hardware encoder runtimes
// (NVENC -> AMF -> Intel oneVPL -> Media Foundation Hardware MFT) and writes Annex-B
// access units directly into the lock-free VDisplayAuRing.
#pragma once

#include "DeviceContext.h"

#include <d3d11.h>

#include <cstdint>
#include <span>
#include <vector>

namespace satellite::vdisplay {

enum class DriverEncoderBackend : uint8_t {
    None = 0,
    Nvenc = 1,
    Amf = 2,
    OneVpl = 3,
    MftHardware = 4,
};

struct InDriverEncodeConfig {
    uint32_t width = 1920U;
    uint32_t height = 1080U;
    uint32_t fps = 60U;
    uint64_t bitsPerSecond = 20'000'000ULL;
    uint32_t maxFrameBytes = satellite::screen::VDISPLAY_AU_SLOT_PAYLOAD_BYTES;
    uint8_t codec = 0U; // 0=H.264, 1=HEVC
    bool hdr10 = false;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
};

struct InDriverEncodeFrame {
    using DirectPublishFn = void (*)(void* ctx, std::span<const uint8_t> annexB, bool keyframe,
                                     bool hdr10, uint32_t encodeUs) noexcept;

    ID3D11Texture2D* surface = nullptr;
    // True when `surface` is a transient IddCx swap-chain texture that MUST NOT
    // be retained or cached past return (before IddCxSwapChainFinishedProcessingFrame).
    bool transientSurface = false;
    uint32_t orderId = 0U;
    uint32_t frame = 0U;
    uint32_t refFrame = 0U;
    uint8_t kind = 0U; // 0=Next, 1=Repair, 2=Keyframe, 3=Again
    uint64_t bitsPerSecond = 0ULL;
    uint32_t targetBytes = 0U;
    uint32_t maxBytes = 0U;
    uint64_t captureQpc = 0ULL;
    uint32_t captureWaitUs = 0U;
    DirectPublishFn directPublish = nullptr;
    void* directPublishCtx = nullptr;
};

struct InDriverEncodeResult {
    bool ok = false;
    bool publishedDirect = false;
    bool leftOut = false;
    bool cannotPredict = false;
    bool keyframe = false;
    bool hdr10 = false;
    uint32_t encodeUs = 0U;
    int64_t errorCode = 0;
    std::span<const uint8_t> annexB;
};

class InDriverEncoder {
  public:
    InDriverEncoder() noexcept = default;
    ~InDriverEncoder();
    InDriverEncoder(const InDriverEncoder&) = delete;
    InDriverEncoder& operator=(const InDriverEncoder&) = delete;

    bool initialize(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept;
    void shutdown() noexcept;
    bool resetInPlace(int64_t& outErrorCode) noexcept;
    // Must be called before releasing cached D3D11 staging pool textures to avoid
    // NVENC resource pointer ABA across pool reallocations.
    void unregisterAllResources() noexcept;

    bool supportsDirectBypass(DXGI_FORMAT format) const noexcept;
    InDriverEncodeResult encode(const InDriverEncodeFrame& frame) noexcept;

    DriverEncoderBackend backend() const noexcept { return backend_; }
    bool initialized() const noexcept { return initialized_; }

  private:
    bool initNvenc(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept;
    bool initAmf(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept;
    bool initVpl(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept;
    bool initMft(const InDriverEncodeConfig& cfg, int64_t& outErrorCode) noexcept;

    InDriverEncodeResult encodeNvenc(const InDriverEncodeFrame& frame) noexcept;
    InDriverEncodeResult encodeMft(const InDriverEncodeFrame& frame) noexcept;

    struct Impl;
    Impl* impl_ = nullptr;
    InDriverEncodeConfig config_{};
    DriverEncoderBackend backend_ = DriverEncoderBackend::None;
    bool initialized_ = false;
    uint64_t frameIndex_ = 0ULL;
    std::vector<uint8_t> outputBuf_;
};

} // namespace satellite::vdisplay
