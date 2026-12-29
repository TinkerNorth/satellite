// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows zero-copy DisplayCaptureHub: captures one physical or virtual display
// source into a 4-slot D3D11 NT-handle shared texture ring (`SHARED_NTHANDLE`
// WITHOUT `KEYEDMUTEX`) synchronized via a shared `ID3D11Fence` (with clean
// Flush fallback on Win10 < 1703).
//
// Binding invariants:
//   - ERR-R4-01: ALL D3D11/DXGI/WGC/ring init, RecreateDevice, and RAII
//     teardown run strictly on captureThread_ inside ScopedPipelineApartment.
//   - ERR-R4-02: Lock-free generation(), atomic adapter LUID / refreshHz,
//     seqlock ringGeneration check, and activeReaders drain before ring swap.
//   - ERR-R4-06: Tracks embeddedCursorConsumers_ so !cursorChannel viewers
//     wake on cursor-only DXGI updates without waking cursor-channel viewers.
//   - Law A4: Zero TrackedMutex / std::mutex / std::condition_variable.
#pragma once

#ifdef _WIN32

#include "core/screen/cursor_shape_ring.h"
#include "core/screen/display_capture_hub.h"
#include "core/screen/pass_count.h"
#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/win_capture_source.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>

namespace satellite::screen::win {

// Section 5.2 single-consumer same-device zero-copy fast path interface.
// When exactly 1 same-adapter consumer is active, WinDisplayCaptureHub invokes
// converter + encoder inline on captureThread_ (0 CopyResource, 0 ID3D11Fence,
// 0 thread hop). When a 2nd consumer attaches, the hub promotes seamlessly to
// the 4-slot SHARED_NTHANDLE ring with a single keyframe bump.
class IDirectFrameConsumer {
  public:
    virtual ~IDirectFrameConsumer() = default;
    virtual bool onDirectAttach(ID3D11Device* device, ID3D11DeviceContext* context,
                                const DisplayCaptureHubInfo& hubInfo, std::string& errorDetail) = 0;
    virtual void onDirectDetach() noexcept = 0;
    virtual bool onDirectFrame(ID3D11Texture2D* srcTex, const CapturedFrameMetaCopy& meta,
                               bool freshPicture, const CursorOverlay& cursor,
                               bool cursorShapeChanged, CursorShapeKind shapeKind, uint32_t shapeW,
                               uint32_t shapeH, uint32_t shapePitch,
                               std::span<const uint8_t> shapeBytes) noexcept = 0;
    virtual bool onDirectIdleTick() noexcept = 0;
    virtual void onDirectBlocked(bool blocked) noexcept = 0;
    virtual void onDirectFatal(int64_t code) noexcept = 0;
    virtual bool promoteToSharedRing() = 0;
};

class WinDisplayCaptureHub final : public IDisplayCaptureHub {
  public:
    static constexpr size_t MAX_CAPTURE_CONSUMERS = MAX_ACTIVE_STREAMS;

    explicit WinDisplayCaptureHub(WinVirtualDisplayPool* vddPool = nullptr,
                                  std::function<void()> onSupportChanged = {},
                                  std::function<void()> onFirstVirtualFrame = {},
                                  std::unique_ptr<IWinCaptureSource> customSource = nullptr);
    ~WinDisplayCaptureHub() override { stop(); }
    WinDisplayCaptureHub(const WinDisplayCaptureHub&) = delete;
    WinDisplayCaptureHub& operator=(const WinDisplayCaptureHub&) = delete;

    bool start(const DisplayCaptureHubStart& spec, std::string& errorDetail) override;
    void stop() noexcept override;
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
    uint64_t generation() const noexcept override {
        return generation_.load(std::memory_order_acquire);
    }
    DisplayCaptureHubInfo info() const override;
    void setCursorSink(ICursorSink* sink) noexcept override {
        cursorSink_.store(sink, std::memory_order_release);
    }
    uint64_t latestFrameSequence() const noexcept override {
        return latestSeq_.load(std::memory_order_acquire);
    }
    bool checkFatalError(int64_t& outCode) const noexcept override {
        if (!captureFailed_.load(std::memory_order_acquire)) return false;
        outCode = captureErrorCode_.load(std::memory_order_relaxed);
        return true;
    }
    bool isBlocked() const noexcept override {
        return captureBlocked_.load(std::memory_order_acquire);
    }
    uint64_t virtualFramesDelivered() const noexcept override {
        return virtualFramesDelivered_.load(std::memory_order_acquire);
    }
    void* nativeHubPointer() noexcept override { return this; }

    bool hasGpuDevice() const noexcept { return hasGpuDevice_.load(std::memory_order_acquire); }

    // Consumer API (called by WinEncodePipeline on its own isolated ID3D11Device):
    struct SharedRingHandles {
        uint64_t generation = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        uint32_t adapterLuidLow = 0;
        int32_t adapterLuidHigh = 0;
        std::array<HANDLE, CAPTURE_HUB_RING_SLOTS> textureHandles{};
        HANDLE fenceHandle = nullptr;
    };

    // Duplicates the current generation's shared NT handles safely under a lock-free
    // atomic reader count so dynamic ring reallocation can never close handles in flight.
    bool duplicateRingHandles(SharedRingHandles& out) const noexcept;

    // Registers/unregisters a per-consumer auto-reset event signaled on every published
    // frame (eliminating shared auto-reset event starvation across sibling pipelines).
    bool registerConsumerEvent(HANDLE eventHandle) noexcept;
    void unregisterConsumerEvent(HANDLE eventHandle) noexcept;
    uint32_t activeSharedConsumerCount() const noexcept;

    // Section 5.2 single-consumer same-device zero-copy fast path control (ScreenWorker only).
    bool tryBindDirectSingleConsumer(IDirectFrameConsumer* consumer, HANDLE orderEvent,
                                     std::string& errorDetail);
    void unbindDirectSingleConsumer(IDirectFrameConsumer* consumer) noexcept;
    void demoteDirectConsumerForSharedRing();
    IDirectFrameConsumer* publishedDirectConsumer() const noexcept {
        return publishedDirectConsumer_.load(std::memory_order_acquire);
    }

    // ERR-R4-06: counts consumers that composite cursor into video (!cursorChannel)
    // so cursor-only DXGI updates wake embedded-cursor pipelines without causing extra
    // GPU work on separate-cursor-channel pipelines.
    void registerEmbeddedCursorConsumer() noexcept {
        embeddedCursorConsumers_.fetch_add(1U, std::memory_order_acq_rel);
    }
    void unregisterEmbeddedCursorConsumer() noexcept {
        uint32_t prev = embeddedCursorConsumers_.load(std::memory_order_acquire);
        while (prev > 0U && !embeddedCursorConsumers_.compare_exchange_weak(
                                prev, prev - 1U, std::memory_order_acq_rel)) {}
    }
    uint64_t cursorPoseGeneration() const noexcept {
        return cursorPoseGen_.load(std::memory_order_acquire);
    }

    // Lock-free cursor overlay + multi-reader zero-alloc CursorShapeRing for GPU compositing
    // in WinEncodePipeline when a viewer does not use the separate cursor channel (M-3 / B-9).
    uint64_t cursorShapeGeneration() const noexcept {
        return cursorShapeRing_ ? cursorShapeRing_->latestGeneration() : 0ULL;
    }
    bool copyCursorShapeIfNewer(uint64_t& lastGen, CursorShapeCopy& out) const noexcept;
    CursorOverlay latestCursorOverlay() const noexcept;

    // Non-blocking lock-free snapshot of the newest published slot; increments
    // `activeReaders` so the producer prefers uncontested slots and waits before
    // ring reallocation. Caller MUST call `releaseSlot(slotIndex)` once done.
    bool acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                           CapturedFrameMetaCopy& outMetaCopy) noexcept;
    void releaseSlot(uint32_t slotIndex) noexcept;

  private:
    struct RingBundle {
        uint64_t generation = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        std::array<ComPtr<ID3D11Texture2D>, CAPTURE_HUB_RING_SLOTS> textures{};
        std::array<UniqueHandle, CAPTURE_HUB_RING_SLOTS> textureHandles{};
        ComPtr<ID3D11Fence> sharedFence;
        UniqueHandle sharedFenceHandle;
    };

    bool initializeOnThread(std::string& errorDetail);
    void upgradeDeviceInterfaces() noexcept;
    void cleanupOnThread() noexcept;
    bool allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                            std::string& errorDetail) noexcept;
    void releaseSharedRing() noexcept;
    void drainAllSlotReaders() const noexcept;
    void publishSlot(uint32_t slotIdx, const CapturedFrameMetaCopy& payload) noexcept;
    void publishMasteringMetadata(const Hdr10MasteringMetadata& meta) noexcept;
    Hdr10MasteringMetadata loadMasteringMetadata() const noexcept;
    void recordVirtualFrameDelivered() noexcept;
    void signalFatalError(int64_t code) noexcept;
    void processPendingDirectOp() noexcept;
    void cacheDirectFrame(ID3D11Texture2D* srcTex, const CapturedFrameMetaCopy& meta,
                          const CursorOverlay& cursor) noexcept;
    void clearDirectCachedFrame() noexcept;
    void publishCachedDirectToRing() noexcept;
    bool replayCachedFrameToDirect() noexcept;
    bool waitStoppableMs(uint32_t ms) const noexcept;
    uint32_t chooseVictimSlot() const noexcept;
    void wakeConsumers() noexcept;
    void captureLoop();

    DisplayCaptureHubStart startSpec_{};
    // Immutable identity published during initializeOnThread() before startDoneEvent_.
    std::string sourceId_;
    uint32_t displayKey_ = 0U;
    std::atomic<uint32_t> refreshHz_{60U};
    std::atomic<uint32_t> adapterLuidLow_{0U};
    std::atomic<int32_t> adapterLuidHigh_{0};
    std::atomic<uint32_t> adapterDeviceId_{0U};
    std::atomic<bool> hasGpuDevice_{false};

    // Seqlock-protected HDR10 mastering metadata (written cold on captureThread_ only).
    mutable std::atomic<uint64_t> metaSeq_{0ULL};
    Hdr10MasteringMetadata masteringMetadata_{};

    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;

    // Producer-owned active ring + lock-free multi-reader published pointer for
    // duplicateRingHandles() (atomic reader count, safe across N concurrent pipelines).
    std::unique_ptr<RingBundle> ownedRing_;
    std::atomic<const RingBundle*> publishedRing_{nullptr};
    mutable std::atomic<uint32_t> ringDupReaders_{0U};

    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};
    std::array<std::atomic<HANDLE>, MAX_CAPTURE_CONSUMERS> consumerEvents_{};
    mutable PassCount consumerWakePass_{};

    // Pre-allocated 4-slot multi-reader cursor shape ring + replay scratch buffer
    // (0 locks, 0 hot-path allocs, avoids 256 KiB stack frame on captureThread_).
    std::unique_ptr<CursorShapeRing> cursorShapeRing_{std::make_unique<CursorShapeRing>()};
    std::unique_ptr<CursorShapeCopy> replayCursorShape_;
    std::atomic<uint8_t> cursorVisible_{0U};
    std::atomic<uint8_t> cursorKind_{static_cast<uint8_t>(CursorShapeKind::None)};
    std::atomic<int32_t> cursorX_{0};
    std::atomic<int32_t> cursorY_{0};
    std::atomic<uint32_t> cursorWidth_{0U};
    std::atomic<uint32_t> cursorHeight_{0U};
    std::atomic<uint32_t> embeddedCursorConsumers_{0U};
    std::atomic<uint64_t> cursorPoseGen_{0ULL};

    bool hasCustomSource_ = false;
    std::unique_ptr<IWinCaptureSource> source_;
    WinVirtualDisplayPool* vddPool_ = nullptr;
    std::function<void()> onSupportChanged_;
    std::function<void()> onFirstVirtualFrame_;
    std::unique_ptr<satdisplay::RingReader> ownedVirtualRing_;
    satdisplay::RingReader* virtualRing_ = nullptr; // either ownedVirtualRing_.get() or borrowed

    UniqueHandle stopEvent_;
    UniqueHandle startDoneEvent_;
    UniqueHandle loopExitedEvent_;
    UniqueHandle wgcFrameEvent_;
    UniqueHandle directOpEvent_;
    UniqueHandle directOpDoneEvent_;
    enum class DirectOpKind : uint8_t { None = 0, Bind = 1, Unbind = 2 };
    std::atomic<uint8_t> directOpKind_{0U};
    IDirectFrameConsumer* pendingDirectConsumer_ = nullptr;
    HANDLE pendingDirectOrderEvent_ = nullptr;
    bool pendingDirectResult_ = false;
    std::string pendingDirectError_;
    IDirectFrameConsumer* directConsumer_ = nullptr; // captureThread_ only
    HANDLE directOrderEvent_ = nullptr;              // captureThread_ only
    std::atomic<IDirectFrameConsumer*> publishedDirectConsumer_{nullptr};
    // BLK-04: latest direct-mode texture/meta cached on captureThread_ (zero per-frame
    // CopyResource: holds AddRef on DxgiCapture/WgcCapture/Ring texture) for instant
    // Frame-0 replay on direct Bind/reconfigure and shared-ring promotion on Unbind.
    ComPtr<ID3D11Texture2D> directCachedTex_;
    CapturedFrameMetaCopy directCachedMeta_{};
    CursorOverlay directCachedCursor_{};
    bool hasDirectCachedFrame_ = false;
    bool directCachedNewerThanRing_ = false;
    bool startOk_ = false;
    std::string startError_;

    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0ULL};
    std::atomic<uint64_t> latestSeq_{0ULL};
    std::atomic<uint32_t> latestSlot_{0U};
    std::atomic<uint64_t> fenceCounter_{0ULL};
    std::atomic<uint32_t> ringWidth_{0U};
    std::atomic<uint32_t> ringHeight_{0U};
    std::atomic<uint32_t> ringFormat_{DXGI_FORMAT_B8G8R8A8_UNORM};
    std::atomic<uint8_t> colorSpace_{static_cast<uint8_t>(CaptureColorSpace::SdrBgra8)};
    std::atomic<bool> captureFailed_{false};
    std::atomic<int64_t> captureErrorCode_{0};
    std::atomic<bool> captureBlocked_{false};
    std::atomic<uint64_t> virtualFramesDelivered_{0ULL};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    uint32_t cursorSeq_ = 0U;
    std::thread captureThread_;
};

} // namespace satellite::screen::win

#endif
