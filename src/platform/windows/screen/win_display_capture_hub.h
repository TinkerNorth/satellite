// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows zero-copy DisplayCaptureHub: captures one physical or virtual display
// source into a 4-slot D3D11 NT-handle shared texture ring (`SHARED_NTHANDLE`
// WITHOUT `KEYEDMUTEX`) synchronized via a shared `ID3D11Fence` (with clean
// Flush fallback on Win10 < 1703). Supports both DXGI Desktop Duplication and
// `satdisplay::RingReader` zero-copy virtual display rings, dynamic HDR10 <-> SDR
// reallocation with lock-free PassCount handle safety, per-consumer wake events
// (zero sibling starvation), and cursor-only fast path forwarding to ICursorSink.
#pragma once

#ifdef _WIN32

#include "core/screen/display_capture_hub.h"
#include "core/screen/pass_count.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace satellite::screen::win {

class WinDisplayCaptureHub final : public IDisplayCaptureHub {
  public:
    static constexpr size_t MAX_CAPTURE_CONSUMERS = MAX_ACTIVE_STREAMS;

    explicit WinDisplayCaptureHub(WinVirtualDisplayPool* vddPool = nullptr) noexcept
        : vddPool_(vddPool) {}
    ~WinDisplayCaptureHub() override { stop(); }
    WinDisplayCaptureHub(const WinDisplayCaptureHub&) = delete;
    WinDisplayCaptureHub& operator=(const WinDisplayCaptureHub&) = delete;

    bool start(const DisplayCaptureHubStart& spec, std::string& errorDetail) override;
    void stop() noexcept override;
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
    DisplayCaptureHubInfo info() const override;
    void setCursorSink(ICursorSink* sink) noexcept override {
        cursorSink_.store(sink, std::memory_order_release);
    }
    uint64_t latestFrameSequence() const noexcept override {
        return latestSeq_.load(std::memory_order_acquire);
    }
    void* nativeHubPointer() noexcept override { return this; }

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
    // PassCount guard so dynamic ring reallocation can never close handles in flight.
    bool duplicateRingHandles(SharedRingHandles& out) const noexcept;

    // Registers/unregisters a per-consumer auto-reset event signaled on every published
    // frame (eliminating shared auto-reset event starvation across sibling pipelines).
    bool registerConsumerEvent(HANDLE eventHandle) noexcept;
    void unregisterConsumerEvent(HANDLE eventHandle) noexcept;

    // Lock-free cursor overlay + PassCount-guarded shape snapshot for GPU compositing
    // in WinEncodePipeline when a viewer does not use the separate cursor channel (M-3).
    struct SharedCursorShape {
        uint64_t generation = 0ULL;
        CursorShapeKind kind = CursorShapeKind::None;
        uint32_t width = 0U;
        uint32_t height = 0U;
        uint32_t pitch = 0U;
        std::vector<uint8_t> bytes;
    };
    uint64_t cursorShapeGeneration() const noexcept {
        return cursorShapeGen_.load(std::memory_order_acquire);
    }
    bool copyCursorShapeIfNewer(uint64_t& lastGen, SharedCursorShape& out) const;
    CursorOverlay latestCursorOverlay() const noexcept;

    // Non-blocking lock-free snapshot of the newest published slot; increments
    // `activeReaders` so the producer prefers uncontested slots. Caller MUST call
    // `releaseSlot(slotIndex)` once its GPU Wait + convert pass is queued.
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

    bool allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                            std::string& errorDetail) noexcept;
    void releaseSharedRing() noexcept;
    uint32_t chooseVictimSlot() const noexcept;
    void wakeConsumers() noexcept;
    void captureLoop();

    DisplayCaptureHubStart startSpec_{};
    // Immutable identity published once in start() before captureThread_ launches.
    std::string sourceId_;
    uint32_t displayKey_ = 0U;
    uint32_t refreshHz_ = 60U;
    uint32_t adapterLuidLow_ = 0U;
    int32_t adapterLuidHigh_ = 0;

    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;

    // Producer-owned active ring + lock-free published pointer for duplicateRingHandles().
    std::unique_ptr<RingBundle> ownedRing_;
    std::atomic<const RingBundle*> publishedRing_{nullptr};
    mutable PassCount ringDupPass_{};

    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};
    std::array<std::atomic<HANDLE>, MAX_CAPTURE_CONSUMERS> consumerEvents_{};
    mutable PassCount consumerWakePass_{};

    // Producer-owned cursor shape + lock-free published snapshot (0 locks on hot threads).
    std::unique_ptr<SharedCursorShape> ownedCursorShape_;
    std::atomic<const SharedCursorShape*> publishedCursorShape_{nullptr};
    mutable PassCount cursorShapePass_{};
    std::atomic<uint64_t> cursorShapeGen_{0ULL};
    std::atomic<uint8_t> cursorVisible_{0U};
    std::atomic<uint8_t> cursorKind_{static_cast<uint8_t>(CursorShapeKind::None)};
    std::atomic<int32_t> cursorX_{0};
    std::atomic<int32_t> cursorY_{0};
    std::atomic<uint32_t> cursorWidth_{0U};
    std::atomic<uint32_t> cursorHeight_{0U};

    DxgiCapture dxgi_;
    WinVirtualDisplayPool* vddPool_ = nullptr;
    std::unique_ptr<satdisplay::RingReader> ownedVirtualRing_;
    satdisplay::RingReader* virtualRing_ = nullptr; // either ownedVirtualRing_.get() or borrowed

    UniqueHandle stopEvent_;
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> latestSeq_{0};
    std::atomic<uint32_t> latestSlot_{0};
    std::atomic<uint64_t> fenceCounter_{0};
    std::atomic<uint32_t> ringWidth_{0};
    std::atomic<uint32_t> ringHeight_{0};
    std::atomic<uint32_t> ringFormat_{DXGI_FORMAT_B8G8R8A8_UNORM};
    std::atomic<uint8_t> colorSpace_{static_cast<uint8_t>(CaptureColorSpace::SdrBgra8)};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    uint32_t cursorSeq_ = 0U;
    std::thread captureThread_;
};

} // namespace satellite::screen::win

#endif
