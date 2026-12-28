// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows zero-copy DisplayCaptureHub: captures one physical or virtual display
// source into a 4-slot D3D11 NT-handle shared texture ring (`SHARED_NTHANDLE`
// WITHOUT `KEYEDMUTEX`) synchronized via a shared `ID3D11Fence` (with clean
// Flush fallback on Win10 < 1703). Supports both DXGI Desktop Duplication and
// `satdisplay::RingReader` zero-copy virtual display rings, dynamic HDR10 <-> SDR
// reallocation, and cursor-only fast path forwarding to ICursorSink.
#pragma once

#ifdef _WIN32

#include "core/screen/display_capture_hub.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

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
    WinDisplayCaptureHub() = default;
    ~WinDisplayCaptureHub() override { stop(); }
    WinDisplayCaptureHub(const WinDisplayCaptureHub&) = delete;
    WinDisplayCaptureHub& operator=(const WinDisplayCaptureHub&) = delete;

    bool start(const DisplayCaptureHubStart& spec, std::string& errorDetail) override;
    void stop() noexcept override;
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
    DisplayCaptureHubInfo info() const noexcept override;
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

    // Duplicates the current generation's shared NT handles for a consumer.
    // Caller owns the returned handles and must CloseHandle them.
    bool duplicateRingHandles(SharedRingHandles& out) const noexcept;

    // Waitable manual/auto-reset event signaled whenever a new frame is published.
    HANDLE frameEvent() const noexcept { return frameEvent_.get(); }

    // Non-blocking lock-free snapshot of the newest published slot; increments
    // `activeReaders` so the producer prefers uncontested slots. Caller MUST call
    // `releaseSlot(slotIndex)` once its GPU Wait + convert pass is queued.
    bool acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                           CapturedFrameSlotMeta& outMetaCopy) noexcept;
    void releaseSlot(uint32_t slotIndex) noexcept;

  private:
    bool allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                            std::string& errorDetail) noexcept;
    void releaseSharedRing() noexcept;
    uint32_t chooseVictimSlot() const noexcept;
    void captureLoop();

    DisplayCaptureHubStart startSpec_{};
    DisplayCaptureHubInfo info_{};
    UniqueModule d3d11Mod_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Fence> sharedFence_;
    UniqueHandle sharedFenceHandle_;

    std::array<ComPtr<ID3D11Texture2D>, CAPTURE_HUB_RING_SLOTS> ringTextures_{};
    std::array<UniqueHandle, CAPTURE_HUB_RING_SLOTS> ringTextureHandles_{};
    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};

    DxgiCapture dxgi_;
    satdisplay::RingReader* virtualRing_ = nullptr; // borrowed from WinVirtualDisplayPool lease

    UniqueHandle stopEvent_;
    UniqueHandle frameEvent_;
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> latestSeq_{0};
    std::atomic<uint32_t> latestSlot_{0};
    std::atomic<uint64_t> fenceCounter_{0};
    std::atomic<uint32_t> ringWidth_{0};
    std::atomic<uint32_t> ringHeight_{0};
    std::atomic<uint32_t> ringFormat_{DXGI_FORMAT_B8G8R8A8_UNORM};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    uint32_t cursorSeq_ = 0U;
    std::thread captureThread_;
};

} // namespace satellite::screen::win

#endif
