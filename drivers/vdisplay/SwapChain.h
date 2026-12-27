// SPDX-License-Identifier: LGPL-3.0-or-later

// Swap-chain drain thread, 3-slot NV12/P010 GPU staging pool, zero-copy bypass
// with 100 ms hold ceiling, and IddCxSetRealtimeGPUPriority management for
// SatelliteVDisplay.dll.
#pragma once

#include "DeviceContext.h"
#include "HardwareCursor.h"
#include "InDriverEncode.h"

#include <d3d11.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace satellite::vdisplay {

inline constexpr size_t SWAPCHAIN_POOL_SLOTS = 3U;
inline constexpr size_t SWAPCHAIN_SRV_CACHE_SLOTS = 8U;

class SwapChainProcessor {
  public:
    SwapChainProcessor(DeviceContext* ctx, IDDCX_SWAPCHAIN swapChain, HANDLE availableBufferEvent,
                       HANDLE cursorDirtyEvent) noexcept;
    ~SwapChainProcessor();
    SwapChainProcessor(const SwapChainProcessor&) = delete;
    SwapChainProcessor& operator=(const SwapChainProcessor&) = delete;

    NTSTATUS start() noexcept;
    void stop() noexcept;
    void requestReset(VDisplayResetKind kind) noexcept;

    bool active() const noexcept { return running_.load(std::memory_order_acquire); }
    bool bypassActive() const noexcept { return bypassActive_.load(std::memory_order_acquire); }
    bool realtimeGpuPrio() const noexcept {
        return realtimeGpuPrioActive_.load(std::memory_order_acquire);
    }

  private:
    void processingLoop();
    bool initD3D11Device() noexcept;
    bool initStagingPool(uint32_t width, uint32_t height, bool hdr10) noexcept;
    bool runFusedConvertPass(ID3D11Texture2D* srcTex, uint32_t srcW, uint32_t srcH,
                             DXGI_FORMAT srcFmt, uint32_t slotIdx, bool hdr10Output,
                             bool cursorSeparate) noexcept;
    void updateCursorOverlayTexture(bool cursorSeparate) noexcept;
    void releaseCursorOverlay() noexcept;
    void releaseStagingPool() noexcept;
    void releaseSrvCache() noexcept;
    ID3D11ShaderResourceView* getOrCreateSrv(ID3D11Texture2D* srcTex, uint32_t srcW, uint32_t srcH,
                                             DXGI_FORMAT srcFmt) noexcept;
    void releaseD3D11() noexcept;
    bool acquireNextBuffer(ID3D11Texture2D** outTex, uint64_t& outPresentQpc,
                           bool& outHdr10Surface) noexcept;
    void finishFrame() noexcept;

    DeviceContext* ctx_ = nullptr;
    IDDCX_SWAPCHAIN swapChain_ = nullptr;
    HANDLE availableBufferEvent_ = nullptr;
    HANDLE cursorDirtyEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> pendingReset_{0U};
    std::atomic<bool> bypassDisabled_{false};
    std::atomic<bool> bypassActive_{false};
    std::atomic<bool> realtimeGpuPrioActive_{false};
    std::atomic<bool> captureOnlyMode_{false};
    std::thread workerThread_;

    HMODULE d3d11Mod_ = nullptr;
    HMODULE dxgiMod_ = nullptr;
    HMODULE d3dCompilerMod_ = nullptr;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* psY_ = nullptr;
    ID3D11PixelShader* psUv_ = nullptr;
    ID3D11PixelShader* psYP010_ = nullptr;
    ID3D11PixelShader* psUvP010_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Buffer* constBuf_ = nullptr;

    struct PoolSlot {
        ID3D11Texture2D* texture = nullptr;
        ID3D11RenderTargetView* rtvY = nullptr;
        ID3D11RenderTargetView* rtvUv = nullptr;
        uint64_t captureQpc = 0ULL;
        uint32_t captureWaitUs = 0U;
        bool valid = false;
    };
    std::array<PoolSlot, SWAPCHAIN_POOL_SLOTS> pool_{};
    uint32_t poolWidth_ = 0U;
    uint32_t poolHeight_ = 0U;
    bool poolHdr10_ = false;
    uint32_t nextPoolSlot_ = 0U;
    int32_t newestPoolSlot_ = -1;
    bool poolFresh_ = false;
    bool cursorDirty_ = false;

    ID3D11Texture2D* cursorTex_ = nullptr;
    ID3D11ShaderResourceView* cursorSrv_ = nullptr;
    uint32_t cursorTexW_ = 0U;
    uint32_t cursorTexH_ = 0U;
    uint32_t cursorShapeGen_ = 0U;
    DriverCursorOverlay cursorOverlay_{};

    struct SrvCacheEntry {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
    };
    std::array<SrvCacheEntry, SWAPCHAIN_SRV_CACHE_SLOTS> srvCache_{};
    size_t srvCacheNextEvict_ = 0U;
    uint32_t srvCacheW_ = 0U;
    uint32_t srvCacheH_ = 0U;
    DXGI_FORMAT srvCacheFmt_ = DXGI_FORMAT_UNKNOWN;

    std::unique_ptr<InDriverEncoder> encoder_;
    uint32_t lastOrderId_ = 0U;
};

} // namespace satellite::vdisplay
