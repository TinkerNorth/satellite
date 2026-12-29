// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core zero-copy capture hub & encode pipeline interfaces.
// Splits single-stream IPicturePort into:
//   - IDisplayCaptureHub: captures each active physical/virtual DisplaySource
//     once into a 4-slot GPU/shared-surface ring with lock-free seqlock metadata.
//   - IEncodePipeline: per-EncodeProfileKey GPU converter + hardware/software
//     encoder consuming from a DisplayCaptureHub via GPU fence wait (zero CPU copy).
#pragma once

#include "core/screen/encode_budget.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_types.h"
#include "core/screen/win_color_math.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace satellite::screen {

inline constexpr size_t CAPTURE_HUB_RING_SLOTS = 4U;

enum class CapturedSurfaceKind : uint8_t {
    None = 0,
    WinD3D11SharedNtHandle = 1,
    LinuxDmaBuf = 2,
    LinuxShm = 3,
    MacCvPixelBuffer = 4,
};

// Plain value snapshot returned to readers after seqlock validation.
struct CapturedFrameMetaCopy {
    uint64_t seq = 0;
    uint64_t ringGeneration = 0; // ERR-R4-02: checked after acquireLatestSlot() to prevent TOCTOU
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

// Atomic seqlock slot payload (zero non-atomic concurrent access; C++20 / TSan clean;
// packed into one exact 64-byte cache line with zero implicit trailing padding).
struct alignas(64) CapturedFrameSlotMeta {
    std::atomic<uint64_t> seq{0}; // odd while producer writes, even when published
    std::atomic<uint64_t> ringGeneration{0};
    std::atomic<uint64_t> fenceValue{0};
    std::atomic<uint64_t> capturedAtSteadyNs{0};
    std::atomic<uint32_t> activeReaders{0};
    std::atomic<uint32_t> width{0};
    std::atomic<uint32_t> height{0};
    std::atomic<uint32_t> nativeFormat{0};
    std::atomic<uint32_t> sdrWhiteNitsBits{0};
    std::atomic<uint32_t> peakNitsBits{0};
    std::atomic<uint8_t> rotation{static_cast<uint8_t>(DisplayRotation::Identity)};
    std::atomic<uint8_t> colorSpace{static_cast<uint8_t>(CaptureColorSpace::SdrBgra8)};
    std::atomic<uint8_t> cursorEmbedded{0};
    uint8_t pad_[5]{};

    void storePayload(const CapturedFrameMetaCopy& src) noexcept {
        ringGeneration.store(src.ringGeneration, std::memory_order_relaxed);
        fenceValue.store(src.fenceValue, std::memory_order_relaxed);
        capturedAtSteadyNs.store(src.capturedAtSteadyNs, std::memory_order_relaxed);
        width.store(src.width, std::memory_order_relaxed);
        height.store(src.height, std::memory_order_relaxed);
        nativeFormat.store(src.nativeFormat, std::memory_order_relaxed);
        rotation.store(static_cast<uint8_t>(src.rotation), std::memory_order_relaxed);
        colorSpace.store(static_cast<uint8_t>(src.colorSpace), std::memory_order_relaxed);
        sdrWhiteNitsBits.store(std::bit_cast<uint32_t>(src.sdrWhiteNits),
                               std::memory_order_relaxed);
        peakNitsBits.store(std::bit_cast<uint32_t>(src.peakNits), std::memory_order_relaxed);
        cursorEmbedded.store(src.cursorEmbedded ? 1U : 0U, std::memory_order_relaxed);
    }

    void loadPayload(CapturedFrameMetaCopy& dst) const noexcept {
        dst.ringGeneration = ringGeneration.load(std::memory_order_relaxed);
        dst.fenceValue = fenceValue.load(std::memory_order_relaxed);
        dst.capturedAtSteadyNs = capturedAtSteadyNs.load(std::memory_order_relaxed);
        dst.width = width.load(std::memory_order_relaxed);
        dst.height = height.load(std::memory_order_relaxed);
        dst.nativeFormat = nativeFormat.load(std::memory_order_relaxed);
        dst.rotation = static_cast<DisplayRotation>(rotation.load(std::memory_order_relaxed));
        dst.colorSpace = static_cast<CaptureColorSpace>(colorSpace.load(std::memory_order_relaxed));
        const uint32_t sdrBits = sdrWhiteNitsBits.load(std::memory_order_relaxed);
        const uint32_t peakBits = peakNitsBits.load(std::memory_order_relaxed);
        dst.sdrWhiteNits = sdrBits != 0U ? std::bit_cast<float>(sdrBits) : DEFAULT_SDR_WHITE_NITS;
        dst.peakNits = peakBits != 0U ? std::bit_cast<float>(peakBits) : DEFAULT_HDR_PEAK_NITS;
        dst.cursorEmbedded = cursorEmbedded.load(std::memory_order_relaxed) != 0U;
    }
};

static_assert(sizeof(CapturedFrameSlotMeta) == 64U,
              "CapturedFrameSlotMeta must occupy one exact 64-byte cache line");

struct DisplayCaptureHubInfo {
    std::string sourceId;
    uint32_t displayKey = 0;
    CapturedSurfaceKind surfaceKind = CapturedSurfaceKind::None;
    uint64_t generation = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    CaptureColorSpace colorSpace = CaptureColorSpace::SdrBgra8;
    Hdr10MasteringMetadata masteringMetadata{};
    uint32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
    uint32_t adapterDeviceId = 0;
};

struct DisplayCaptureHubStart {
    std::string sourceId;
    // OS-enumerated display identifier (e.g. "disp:<8-hex>" from IVirtualDisplayPool::info())
    // when different from the logical registry sourceId (e.g. "virtual:1").
    std::string captureDisplayId;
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
    // ERR-R4-02: lock-free ring generation check for hot encode loops (zero string copy).
    virtual uint64_t generation() const noexcept = 0;
    virtual DisplayCaptureHubInfo info() const = 0;
    virtual void setCursorSink(ICursorSink* sink) noexcept = 0;
    virtual uint64_t latestFrameSequence() const noexcept = 0;
    // Lock-free capture fault / UAC blocked / virtual frame progress queries.
    virtual bool checkFatalError(int64_t& outCode) const noexcept {
        (void)outCode;
        return false;
    }
    virtual bool isBlocked() const noexcept { return false; }
    virtual uint64_t virtualFramesDelivered() const noexcept { return 0ULL; }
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

enum class PipelineReconfigureResult : uint8_t {
    UnsupportedOrFailed = 0,
    Applied = 1,
    RolledBack = 2,
};

class IEncodePipeline {
  public:
    virtual ~IEncodePipeline() = default;
    virtual bool start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec, IPictureSink& sink,
                       std::string& errorDetail) = 0;
    // Optional in-place reconfigure preserving the active capture hub & D3D11 device
    // (with RES-7 rollback on failure).
    virtual PipelineReconfigureResult reconfigure(const EncodePipelineStart& next,
                                                  std::string& errorDetail) {
        (void)next;
        (void)errorDetail;
        return PipelineReconfigureResult::UnsupportedOrFailed;
    }
    virtual void stop() noexcept = 0;
    virtual void setTargetBitrate(uint64_t bps) noexcept = 0;
    virtual void requestKeyframe() noexcept = 0;
    // Hot-thread wake signal when a subscriber's PictureLink has a fresh order
    // (Again / Keyframe / Repair) on a static screen. Must be lock-free/noexcept.
    virtual void orderChanged() noexcept {}
    virtual bool running() const noexcept = 0;
};

// Factory hooks injected by platform screen host factories (and test fakes) to
// construct IDisplayCaptureHub / IEncodePipeline instances and probe GPUs.
struct EncodePoolFactories {
    std::function<std::unique_ptr<IDisplayCaptureHub>()> makeCaptureHub;
    std::function<std::unique_ptr<IEncodePipeline>()> makeEncodePipeline;
    std::function<std::vector<EncodeAdapterCapacity>()> probeAdapters;
};

} // namespace satellite::screen
