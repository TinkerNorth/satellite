// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core zero-copy capture hub & encode pipeline interfaces.
// Splits single-stream IPicturePort into:
//   - IDisplayCaptureHub: captures each active physical/virtual DisplaySource
//     once into a 4-slot GPU/shared-surface ring with lock-free seqlock metadata.
//   - IEncodePipeline: per-EncodeProfileKey GPU converter + hardware/software
//     encoder consuming from a DisplayCaptureHub via GPU fence wait (zero CPU copy).
#pragma once

#include "core/screen/picture_port.h"
#include "core/screen/stream_registry.h"
#include "core/screen/win_color_math.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace satellite::screen {

inline constexpr size_t CAPTURE_HUB_RING_SLOTS = 4U;

enum class CapturedSurfaceKind : uint8_t {
    None = 0,
    WinD3D11SharedNtHandle = 1,
    LinuxDmaBuf = 2,
    LinuxShm = 3,
    MacCvPixelBuffer = 4,
};

struct alignas(64) CapturedFrameSlotMeta {
    std::atomic<uint64_t> seq{0}; // odd while producer writes, even when published
    std::atomic<uint32_t> activeReaders{0};
    uint64_t fenceValue = 0;
    uint64_t capturedAtSteadyNs = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t nativeFormat = 0; // DXGI_FORMAT / DRM_FORMAT / OSType
    DisplayRotation rotation = DisplayRotation::Identity;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    float sdrWhiteNits = DEFAULT_SDR_WHITE_NITS;
    float peakNits = DEFAULT_HDR_PEAK_NITS;
    bool cursorEmbedded = false;
};

struct DisplayCaptureHubInfo {
    std::string sourceId;
    uint32_t displayKey = 0;
    CapturedSurfaceKind surfaceKind = CapturedSurfaceKind::None;
    uint64_t generation = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    uint32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
};

struct DisplayCaptureHubStart {
    std::string sourceId;
    DisplaySourceKind kind = DisplaySourceKind::Physical;
    uint64_t virtualLeaseId = 0;
    void* virtualRingOpaque = nullptr;
    bool cursorChannel = false;
};

class IDisplayCaptureHub {
  public:
    virtual ~IDisplayCaptureHub() = default;
    virtual bool start(const DisplayCaptureHubStart& spec, std::string& errorDetail) = 0;
    virtual void stop() noexcept = 0;
    virtual bool running() const noexcept = 0;
    virtual DisplayCaptureHubInfo info() const noexcept = 0;
    virtual void setCursorSink(ICursorSink* sink) noexcept = 0;
    virtual uint64_t latestFrameSequence() const noexcept = 0;
    // Opaque native handle for the OS-matching IEncodePipeline (Win/Linux/macOS).
    virtual void* nativeHubPointer() noexcept = 0;
};

struct EncodePipelineStart {
    uint32_t pipelineId = 0;
    EncodeProfileKey profile{};
    VideoParams video{};
    uint64_t initialBps = 20'000'000ULL;
    uint32_t maxFrameBytes = 0;
    uint32_t adapterIndex = 0;
    bool allowSoftwareFallback = false;
    HdrMode hdrMode = HdrMode::Auto;
};

class IEncodePipeline {
  public:
    virtual ~IEncodePipeline() = default;
    virtual bool start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec, IPictureSink& sink,
                       std::string& errorDetail) = 0;
    virtual void stop() noexcept = 0;
    virtual void setTargetBitrate(uint64_t bps) noexcept = 0;
    virtual void requestKeyframe() noexcept = 0;
    virtual bool running() const noexcept = 0;
};

} // namespace satellite::screen
