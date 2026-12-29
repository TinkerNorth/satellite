// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_display_capture_hub.h"

#include "core/screen/win_picture_policy.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/wgc_capture.h"
#include "platform/windows/screen/win_thread_env.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace satellite::screen::win {

namespace {

// Single production capture-source wrapper owning DxgiCapture + WgcCapture
// strictly inside win_display_capture_hub.cpp (Law A3).
class RealWinCaptureSource final : public IWinCaptureSource {
  public:
    ~RealWinCaptureSource() override { shutdown(); }

    void setWgcFrameArrivedEvent(HANDLE event) noexcept override {
        wgcFrameEvent_ = event;
        wgc_.setFrameArrivedEvent(event);
    }

    bool initializeDxgi(std::string& errorDetail, int64_t& errorCode,
                        std::string_view targetDisplayId, bool failIfTargetNotFound) override {
        usingWgc_ = false;
        wgc_.shutdown();
        fallbackContext_.reset();
        fallbackDevice_.reset();
        fallbackD3D11Mod_.reset();
        if (!dxgi_.initialize(errorDetail, errorCode, targetDisplayId, failIfTargetNotFound)) {
            return false;
        }
        wgcDisplay_ = dxgi_.display();
        return true;
    }

    bool initializeWgcFallback(std::string_view targetDisplayId, std::string& errorDetail,
                               int64_t& errorCode) override {
        wgcDisplay_ = probeDisplayById(targetDisplayId);
        if (!wgcDisplay_.hasDisplay || wgcDisplay_.monitor == nullptr) {
            errorDetail = "No monitor available for Windows.Graphics.Capture fallback.";
            errorCode = static_cast<int64_t>(DXGI_ERROR_NOT_FOUND);
            return false;
        }
        ID3D11Device* wgcDevice = dxgi_.device();
        ID3D11DeviceContext* wgcContext = dxgi_.context();
        if (wgcDevice == nullptr || wgcContext == nullptr) {
            dxgi_.shutdown();
            if (!createD3D11DeviceForAdapterLuid(
                    wgcDisplay_.displayAdapter.luidLow, wgcDisplay_.displayAdapter.luidHigh,
                    fallbackD3D11Mod_, fallbackDevice_, fallbackContext_, errorDetail, errorCode)) {
                return false;
            }
            wgcDevice = fallbackDevice_.get();
            wgcContext = fallbackContext_.get();
        }
        wgc_.setFrameArrivedEvent(wgcFrameEvent_);
        if (!wgc_.initialize(wgcDevice, wgcContext, wgcDisplay_.monitor, wgcDisplay_.width,
                             wgcDisplay_.height, errorDetail, errorCode)) {
            return false;
        }
        usingWgc_ = true;
        return true;
    }

    bool switchToWgc(std::string& errorDetail, int64_t& errorCode) override {
        const WinDisplaySnapshot& disp = dxgi_.display();
        if (disp.monitor == nullptr || dxgi_.device() == nullptr || dxgi_.context() == nullptr) {
            return initializeWgcFallback(disp.displayId, errorDetail, errorCode);
        }
        wgcDisplay_ = disp;
        wgc_.setFrameArrivedEvent(wgcFrameEvent_);
        if (!wgc_.initialize(dxgi_.device(), dxgi_.context(), disp.monitor, disp.width, disp.height,
                             errorDetail, errorCode)) {
            return false;
        }
        usingWgc_ = true;
        return true;
    }

    bool usingWgc() const noexcept override { return usingWgc_; }

    DxgiAcquiredFrame acquireDxgi(uint32_t timeoutMs) override { return dxgi_.acquire(timeoutMs); }

    WgcAcquiredFrame acquireWgc() override { return wgc_.acquire(); }

    bool reacquireDuplication(std::string& errorDetail, int64_t& errorCode) override {
        return dxgi_.reacquireDuplication(errorDetail, errorCode);
    }

    bool recreateDevice(std::string& errorDetail, int64_t& errorCode) override {
        wgc_.shutdown();
        usingWgc_ = false;
        if (!dxgi_.recreateDevice(errorDetail, errorCode)) return false;
        wgcDisplay_ = dxgi_.display();
        return true;
    }

    ID3D11Device* device() const noexcept override {
        return fallbackDevice_ ? fallbackDevice_.get() : dxgi_.device();
    }

    ID3D11DeviceContext* context() const noexcept override {
        return fallbackContext_ ? fallbackContext_.get() : dxgi_.context();
    }

    const WinDisplaySnapshot& display() const noexcept override {
        return usingWgc_ ? wgcDisplay_ : dxgi_.display();
    }

    void shutdown() noexcept override {
        wgc_.shutdown();
        fallbackContext_.reset();
        fallbackDevice_.reset();
        fallbackD3D11Mod_.reset();
        dxgi_.shutdown();
        usingWgc_ = false;
    }

  private:
    DxgiCapture dxgi_;
    WgcCapture wgc_;
    UniqueModule fallbackD3D11Mod_;
    ComPtr<ID3D11Device> fallbackDevice_;
    ComPtr<ID3D11DeviceContext> fallbackContext_;
    WinDisplaySnapshot wgcDisplay_{};
    HANDLE wgcFrameEvent_ = nullptr;
    bool usingWgc_ = false;
};

uint64_t steadyNowNs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

DXGI_FORMAT dxgiFormatForTexture(ID3D11Texture2D* tex) noexcept {
    if (tex == nullptr) return DXGI_FORMAT_B8G8R8A8_UNORM;
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    return desc.Format;
}

CaptureColorSpace colorSpaceForRing(DXGI_FORMAT fmt, uint32_t rawCs) noexcept {
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) return CaptureColorSpace::ScRgbLinearFp16;
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
        rawCs == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)) {
        return CaptureColorSpace::Hdr10PqBt2020;
    }
    return CaptureColorSpace::SdrBgra8;
}

void waitPassClear(const PassCount& pass) noexcept {
    const uint64_t seen = pass.now();
    if ((seen & 1ULL) == 0ULL) return;
    while (!pass.isPast(seen)) { std::this_thread::yield(); }
}

} // namespace

WinDisplayCaptureHub::WinDisplayCaptureHub(WinVirtualDisplayPool* vddPool,
                                           std::function<void()> onSupportChanged,
                                           std::function<void()> onFirstVirtualFrame,
                                           std::unique_ptr<IWinCaptureSource> customSource)
    : hasCustomSource_(customSource != nullptr),
      source_(customSource ? std::move(customSource) : std::make_unique<RealWinCaptureSource>()),
      vddPool_(vddPool), onSupportChanged_(std::move(onSupportChanged)),
      onFirstVirtualFrame_(std::move(onFirstVirtualFrame)) {}

bool WinDisplayCaptureHub::start(const DisplayCaptureHubStart& spec, std::string& errorDetail) {
    stop();
    startSpec_ = spec;
    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    startDoneEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    loopExitedEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    wgcFrameEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    directOpEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    directOpDoneEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_ || !startDoneEvent_ || !loopExitedEvent_ || !wgcFrameEvent_ ||
        !directOpEvent_ || !directOpDoneEvent_) {
        errorDetail = "Failed to create WinDisplayCaptureHub events.";
        stop();
        return false;
    }

    startOk_ = false;
    startError_.clear();
    directOpKind_.store(static_cast<uint8_t>(DirectOpKind::None), std::memory_order_release);
    pendingDirectConsumer_ = nullptr;
    pendingDirectOrderEvent_ = nullptr;
    pendingDirectResult_ = false;
    pendingDirectError_.clear();
    directConsumer_ = nullptr;
    directOrderEvent_ = nullptr;
    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
    if (!replayCursorShape_) { replayCursorShape_ = std::make_unique<CursorShapeCopy>(); }
    clearDirectCachedFrame();
    captureFailed_.store(false, std::memory_order_release);
    captureErrorCode_.store(0, std::memory_order_release);
    captureBlocked_.store(false, std::memory_order_release);
    virtualFramesDelivered_.store(0ULL, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);

    // ERR-R4-01: spawn captureThread_ first so ALL D3D11/DXGI/WGC/WinRT init and
    // RAII teardown execute strictly on captureThread_ inside ScopedPipelineApartment.
    captureThread_ = std::thread(&WinDisplayCaptureHub::captureLoop, this);
    WaitForSingleObject(startDoneEvent_.get(), INFINITE);

    if (!startOk_) {
        errorDetail = startError_;
        if (captureThread_.joinable()) captureThread_.join();
        directOpDoneEvent_.reset();
        directOpEvent_.reset();
        loopExitedEvent_.reset();
        stopEvent_.reset();
        startDoneEvent_.reset();
        wgcFrameEvent_.reset();
        return false;
    }
    return true;
}

void WinDisplayCaptureHub::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) SetEvent(stopEvent_.get());
    if (directOpEvent_) SetEvent(directOpEvent_.get());
    if (wgcFrameEvent_) SetEvent(wgcFrameEvent_.get());
    wakeConsumers();
    if (captureThread_.joinable()) captureThread_.join();
    running_.store(false, std::memory_order_release);
    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
    if (cursorShapeRing_) { cursorShapeRing_->reset(); }
    for (auto& slot : consumerEvents_) slot.store(nullptr, std::memory_order_seq_cst);
    directOpDoneEvent_.reset();
    directOpEvent_.reset();
    wgcFrameEvent_.reset();
    loopExitedEvent_.reset();
    startDoneEvent_.reset();
    stopEvent_.reset();
}

void WinDisplayCaptureHub::upgradeDeviceInterfaces() noexcept {
    device5_.reset();
    context4_.reset();
    if (device_) {
        ID3D11Device5* d5 = nullptr;
        if (SUCCEEDED(
                device_->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&d5))) &&
            d5 != nullptr) {
            device5_.reset(d5);
        }
    }
    if (context_) {
        ID3D11DeviceContext4* c4 = nullptr;
        if (SUCCEEDED(context_->QueryInterface(__uuidof(ID3D11DeviceContext4),
                                               reinterpret_cast<void**>(&c4))) &&
            c4 != nullptr) {
            context4_.reset(c4);
        }
    }
    hasGpuDevice_.store(static_cast<bool>(device_) && static_cast<bool>(context_),
                        std::memory_order_release);
}

bool WinDisplayCaptureHub::initializeOnThread(std::string& errorDetail) {
    int64_t errCode = 0;
    uint32_t initW = 1920U;
    uint32_t initH = 1080U;
    CaptureColorSpace initCs = CaptureColorSpace::SdrBgra8;

    source_->setWgcFrameArrivedEvent(wgcFrameEvent_.get());

    if (!hasCustomSource_ && startSpec_.kind == DisplaySourceKind::Virtual &&
        (startSpec_.virtualRingOpaque != nullptr ||
         (vddPool_ != nullptr && startSpec_.virtualLeaseId != 0ULL))) {
        // Item 13: open the virtual frame ring on the virtual display's own adapter LUID
        // when populated (fixes headless and multi-GPU virtual display hosts).
        const WinDisplaySnapshot primary = probePrimaryDisplay();
        uint32_t targetLuidLow = primary.displayAdapter.luidLow;
        int32_t targetLuidHigh = primary.displayAdapter.luidHigh;
        uint32_t targetRefresh = primary.refreshHz > 0U ? primary.refreshHz : 60U;
        if (vddPool_ != nullptr && startSpec_.virtualLeaseId != 0ULL) {
            if (const auto vinfo = vddPool_->info(startSpec_.virtualLeaseId)) {
                if (vinfo->adapterLuidLow != 0U || vinfo->adapterLuidHigh != 0) {
                    targetLuidLow = vinfo->adapterLuidLow;
                    targetLuidHigh = vinfo->adapterLuidHigh;
                }
                if (vinfo->refreshHz > 0U) targetRefresh = vinfo->refreshHz;
            }
        }
        if (!createD3D11DeviceForAdapterLuid(targetLuidLow, targetLuidHigh, d3d11Mod_, device_,
                                             context_, errorDetail, errCode)) {
            return false;
        }
        if (startSpec_.virtualRingOpaque != nullptr) {
            virtualRing_ = static_cast<satdisplay::RingReader*>(startSpec_.virtualRingOpaque);
        } else {
            for (int attempt = 0; attempt < 15 && !stopRequested_.load(std::memory_order_acquire);
                 ++attempt) {
                std::string ringErr;
                ownedVirtualRing_ =
                    vddPool_->openFrameRing(startSpec_.virtualLeaseId, *device_.get(), ringErr);
                if (ownedVirtualRing_) break;
                if (!waitStoppableMs(40U)) break;
            }
            virtualRing_ = ownedVirtualRing_.get();
        }
        if (virtualRing_ != nullptr) {
            sourceId_ = startSpec_.sourceId;
            displayKey_ = displayKeyFromId(sourceId_);
            initW = virtualRing_->width() > 0U ? virtualRing_->width() : 1920U;
            initH = virtualRing_->height() > 0U ? virtualRing_->height() : 1080U;
            refreshHz_.store(targetRefresh, std::memory_order_release);
            adapterLuidLow_.store(targetLuidLow, std::memory_order_release);
            adapterLuidHigh_.store(targetLuidHigh, std::memory_order_release);
            adapterDeviceId_.store(primary.displayAdapter.deviceId, std::memory_order_release);
            publishMasteringMetadata(primary.masteringMetadata);
        } else {
            context_.reset();
            device_.reset();
            d3d11Mod_.reset();
        }
    }

    if (virtualRing_ == nullptr) {
        const std::string dxgiTargetId = !startSpec_.captureDisplayId.empty()
                                             ? startSpec_.captureDisplayId
                                             : startSpec_.sourceId;
        const bool strictTarget = (startSpec_.kind == DisplaySourceKind::Virtual) ||
                                  (!dxgiTargetId.empty() && dxgiTargetId != "primary");
        bool dxgiOk = false;
        const int maxAttempts = (startSpec_.kind == DisplaySourceKind::Virtual) ? 15 : 1;
        for (int attempt = 0;
             attempt < maxAttempts && !stopRequested_.load(std::memory_order_acquire); ++attempt) {
            if (source_->initializeDxgi(errorDetail, errCode, dxgiTargetId, strictTarget)) {
                dxgiOk = true;
                break;
            }
            if (errCode == static_cast<int64_t>(DXGI_ERROR_UNSUPPORTED)) break;
            if (attempt + 1 < maxAttempts && !waitStoppableMs(40U)) break;
        }
        // Item 4: seamless WGC fallback when DXGI Desktop Duplication returns UNSUPPORTED.
        if (!dxgiOk) {
            if (errCode == static_cast<int64_t>(DXGI_ERROR_UNSUPPORTED)) {
                if (!source_->initializeWgcFallback(dxgiTargetId, errorDetail, errCode)) {
                    return false;
                }
            } else {
                return false;
            }
        }
        device_.reset(source_->device());
        if (device_) device_->AddRef();
        context_.reset(source_->context());
        if (context_) context_->AddRef();
        const WinDisplaySnapshot& disp = source_->display();
        sourceId_ = startSpec_.sourceId.empty() ? disp.displayId : startSpec_.sourceId;
        displayKey_ = displayKeyFromId(sourceId_);
        initW = disp.width > 0U ? disp.width : 1920U;
        initH = disp.height > 0U ? disp.height : 1080U;
        refreshHz_.store(disp.refreshHz > 0U ? disp.refreshHz : 60U, std::memory_order_release);
        initCs = disp.colorSpace;
        adapterLuidLow_.store(disp.displayAdapter.luidLow, std::memory_order_release);
        adapterLuidHigh_.store(disp.displayAdapter.luidHigh, std::memory_order_release);
        adapterDeviceId_.store(disp.displayAdapter.deviceId, std::memory_order_release);
        publishMasteringMetadata(disp.masteringMetadata);
    }

    if (!hasCustomSource_ && (!device_ || !context_)) {
        errorDetail = "WinDisplayCaptureHub failed to acquire a D3D11 device.";
        return false;
    }

    colorSpace_.store(static_cast<uint8_t>(initCs), std::memory_order_release);
    upgradeDeviceInterfaces();

    const DXGI_FORMAT initFmt =
        virtualRing_ != nullptr ? virtualRing_->format() : DXGI_FORMAT_B8G8R8A8_UNORM;
    return allocateSharedRing(initW, initH, initFmt, errorDetail);
}

void WinDisplayCaptureHub::cleanupOnThread() noexcept {
    const ScopedThreadRole coldCleanup(ThreadRole::Background);
    // BLK-03: reject any pending Bind, detach any active direct consumer, signal
    // directOpDoneEvent_, and clear running_ strictly AFTER onDirectDetach() returns,
    // then release all GPU resources and finally signal manual-reset loopExitedEvent_.
    const auto op = static_cast<DirectOpKind>(directOpKind_.load(std::memory_order_acquire));
    if (op == DirectOpKind::Bind) {
        pendingDirectResult_ = false;
        pendingDirectError_ = "Capture hub exited before direct bind completed.";
    }
    if (directConsumer_ != nullptr) {
        directConsumer_->onDirectDetach();
        directConsumer_ = nullptr;
        directOrderEvent_ = nullptr;
        publishedDirectConsumer_.store(nullptr, std::memory_order_release);
    }
    directOpKind_.store(static_cast<uint8_t>(DirectOpKind::None), std::memory_order_release);
    if (directOpDoneEvent_) SetEvent(directOpDoneEvent_.get());
    running_.store(false, std::memory_order_release);

    clearDirectCachedFrame();
    replayCursorShape_.reset();
    releaseSharedRing();
    if (source_) source_->shutdown();
    virtualRing_ = nullptr;
    ownedVirtualRing_.reset();
    context4_.reset();
    device5_.reset();
    context_.reset();
    device_.reset();
    d3d11Mod_.reset();
    hasGpuDevice_.store(false, std::memory_order_release);
    if (loopExitedEvent_) SetEvent(loopExitedEvent_.get());
}

bool WinDisplayCaptureHub::copyCursorShapeIfNewer(uint64_t& lastGen,
                                                  CursorShapeCopy& out) const noexcept {
    return cursorShapeRing_ ? cursorShapeRing_->copyIfNewer(lastGen, out) : false;
}

CursorOverlay WinDisplayCaptureHub::latestCursorOverlay() const noexcept {
    CursorOverlay ov;
    ov.visible = cursorVisible_.load(std::memory_order_acquire) != 0U;
    ov.kind = static_cast<CursorShapeKind>(cursorKind_.load(std::memory_order_relaxed));
    ov.x = cursorX_.load(std::memory_order_relaxed);
    ov.y = cursorY_.load(std::memory_order_relaxed);
    ov.width = cursorWidth_.load(std::memory_order_relaxed);
    ov.height = cursorHeight_.load(std::memory_order_relaxed);
    return ov;
}

void WinDisplayCaptureHub::publishMasteringMetadata(const Hdr10MasteringMetadata& meta) noexcept {
    const uint64_t cur = metaSeq_.load(std::memory_order_relaxed);
    metaSeq_.store(cur + 1ULL, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    masteringMetadata_ = meta;
    std::atomic_thread_fence(std::memory_order_release);
    metaSeq_.store(cur + 2ULL, std::memory_order_release);
}

Hdr10MasteringMetadata WinDisplayCaptureHub::loadMasteringMetadata() const noexcept {
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = metaSeq_.load(std::memory_order_acquire);
        if ((s1 & 1ULL) != 0ULL) continue;
        const Hdr10MasteringMetadata copy = masteringMetadata_;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (metaSeq_.load(std::memory_order_relaxed) == s1) return copy;
    }
    return {};
}

DisplayCaptureHubInfo WinDisplayCaptureHub::info() const {
    DisplayCaptureHubInfo out;
    out.sourceId = sourceId_;
    out.displayKey = displayKey_;
    out.surfaceKind = CapturedSurfaceKind::WinD3D11SharedNtHandle;
    out.generation = generation_.load(std::memory_order_acquire);
    out.width = ringWidth_.load(std::memory_order_acquire);
    out.height = ringHeight_.load(std::memory_order_acquire);
    out.refreshHz = refreshHz_.load(std::memory_order_acquire);
    out.colorSpace = static_cast<CaptureColorSpace>(colorSpace_.load(std::memory_order_acquire));
    out.masteringMetadata = loadMasteringMetadata();
    out.adapterLuidLow = adapterLuidLow_.load(std::memory_order_acquire);
    out.adapterLuidHigh = adapterLuidHigh_.load(std::memory_order_acquire);
    out.adapterDeviceId = adapterDeviceId_.load(std::memory_order_acquire);
    return out;
}

void WinDisplayCaptureHub::drainAllSlotReaders() const noexcept {
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        while (slots_[i].activeReaders.load(std::memory_order_seq_cst) != 0U) {
            std::this_thread::yield();
        }
    }
}

bool WinDisplayCaptureHub::allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                                              std::string& errorDetail) noexcept {
    if (width == 0U || height == 0U) return false;
    if (!device_ && !hasCustomSource_) return false;

    auto next = std::make_unique<RingBundle>();
    next->width = width;
    next->height = height;
    next->format = format;

    if (device_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1U;
        desc.ArraySize = 1U;
        desc.Format = format;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // SHARED_NTHANDLE WITHOUT SHARED_KEYEDMUTEX so multiple concurrent encoders
        // never serialize on AcquireSync/ReleaseSync!
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

        for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
            ID3D11Texture2D* rawTex = nullptr;
            HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &rawTex);
            if (FAILED(hr) || rawTex == nullptr) {
                errorDetail = "CreateTexture2D failed for shared capture hub slot.";
                return false;
            }
            next->textures[i].reset(rawTex);

            ComPtr<IDXGIResource1> res1;
            IDXGIResource1* rawRes1 = nullptr;
            hr = rawTex->QueryInterface(__uuidof(IDXGIResource1),
                                        reinterpret_cast<void**>(&rawRes1));
            if (FAILED(hr) || rawRes1 == nullptr) {
                errorDetail = "QueryInterface(IDXGIResource1) failed on shared texture.";
                return false;
            }
            res1.reset(rawRes1);

            HANDLE ntHandle = nullptr;
            hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &ntHandle);
            if (FAILED(hr) || ntHandle == nullptr) {
                errorDetail = "IDXGIResource1::CreateSharedHandle failed.";
                return false;
            }
            next->textureHandles[i].reset(ntHandle);
        }

        if (device5_) {
            ID3D11Fence* rawFence = nullptr;
            if (SUCCEEDED(device5_->CreateFence(0ULL, D3D11_FENCE_FLAG_SHARED,
                                                __uuidof(ID3D11Fence),
                                                reinterpret_cast<void**>(&rawFence))) &&
                rawFence != nullptr) {
                next->sharedFence.reset(rawFence);
                HANDLE fenceNt = nullptr;
                constexpr DWORD kFenceGenericAll = 0x10000000UL;
                if (SUCCEEDED(next->sharedFence->CreateSharedHandle(nullptr, kFenceGenericAll,
                                                                    nullptr, &fenceNt)) &&
                    fenceNt != nullptr) {
                    next->sharedFenceHandle.reset(fenceNt);
                }
            }
        }
    }

    const uint64_t newGen = generation_.load(std::memory_order_relaxed) + 1ULL;
    next->generation = newGen;

    // ERR-R4-02 / BLK-01 (Dekker seq_cst store-load ordering):
    // Unpublish ring, zero latestSeq_ AND every slot's seq BEFORE draining
    // ringDupReaders_ and activeReaders. NEVER store(0U) into activeReaders!
    std::unique_ptr<RingBundle> retired = std::move(ownedRing_);
    publishedRing_.store(nullptr, std::memory_order_seq_cst);
    latestSeq_.store(0ULL, std::memory_order_seq_cst);
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        slots_[i].seq.store(0ULL, std::memory_order_seq_cst);
    }
    generation_.store(newGen, std::memory_order_seq_cst);
    if (retired) {
        while (ringDupReaders_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
        drainAllSlotReaders();
    }

    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        slots_[i].ringGeneration.store(newGen, std::memory_order_release);
    }

    ownedRing_ = std::move(next);
    ringWidth_.store(width, std::memory_order_release);
    ringHeight_.store(height, std::memory_order_release);
    ringFormat_.store(static_cast<uint32_t>(format), std::memory_order_release);
    publishedRing_.store(ownedRing_.get(), std::memory_order_seq_cst);
    return true;
}

void WinDisplayCaptureHub::releaseSharedRing() noexcept {
    // BLK-01: unpublish ring and clear latestSeq_ + every slot's seq (seq_cst)
    // BEFORE draining readers so no concurrent acquireLatestSlot() can observe
    // a stale valid slot after drainAllSlotReaders() returns.
    publishedRing_.store(nullptr, std::memory_order_seq_cst);
    latestSeq_.store(0ULL, std::memory_order_seq_cst);
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        slots_[i].seq.store(0ULL, std::memory_order_seq_cst);
    }
    while (ringDupReaders_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    drainAllSlotReaders();
    ownedRing_.reset();
}

bool WinDisplayCaptureHub::duplicateRingHandles(SharedRingHandles& out) const noexcept {
    out = {};
    ringDupReaders_.fetch_add(1U, std::memory_order_seq_cst);
    const RingBundle* const ring = publishedRing_.load(std::memory_order_seq_cst);
    if (ring == nullptr || ring->generation == 0ULL) {
        ringDupReaders_.fetch_sub(1U, std::memory_order_release);
        return false;
    }
    if (hasGpuDevice_.load(std::memory_order_acquire)) {
        const HANDLE self = GetCurrentProcess();
        for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
            if (!ring->textureHandles[i] ||
                DuplicateHandle(self, ring->textureHandles[i].get(), self, &out.textureHandles[i],
                                0U, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
                for (size_t j = 0U; j < i; ++j) {
                    if (out.textureHandles[j] != nullptr) CloseHandle(out.textureHandles[j]);
                    out.textureHandles[j] = nullptr;
                }
                ringDupReaders_.fetch_sub(1U, std::memory_order_release);
                return false;
            }
        }
        if (ring->sharedFenceHandle) {
            (void)DuplicateHandle(self, ring->sharedFenceHandle.get(), self, &out.fenceHandle, 0U,
                                  FALSE, DUPLICATE_SAME_ACCESS);
        }
    }
    out.generation = ring->generation;
    out.width = ring->width;
    out.height = ring->height;
    out.format = ring->format;
    out.adapterLuidLow = adapterLuidLow_.load(std::memory_order_acquire);
    out.adapterLuidHigh = adapterLuidHigh_.load(std::memory_order_acquire);
    ringDupReaders_.fetch_sub(1U, std::memory_order_release);
    return true;
}

bool WinDisplayCaptureHub::registerConsumerEvent(HANDLE eventHandle) noexcept {
    if (eventHandle == nullptr) return false;
    for (auto& slot : consumerEvents_) {
        HANDLE expected = nullptr;
        if (slot.compare_exchange_strong(expected, eventHandle, std::memory_order_seq_cst,
                                         std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void WinDisplayCaptureHub::unregisterConsumerEvent(HANDLE eventHandle) noexcept {
    if (eventHandle == nullptr) return;
    bool removed = false;
    for (auto& slot : consumerEvents_) {
        HANDLE expected = eventHandle;
        if (slot.compare_exchange_strong(expected, nullptr, std::memory_order_seq_cst,
                                         std::memory_order_relaxed)) {
            removed = true;
            break;
        }
    }
    if (removed) waitPassClear(consumerWakePass_);
}

uint32_t WinDisplayCaptureHub::activeSharedConsumerCount() const noexcept {
    uint32_t count = 0U;
    for (const auto& slot : consumerEvents_) {
        if (slot.load(std::memory_order_acquire) != nullptr) ++count;
    }
    return count;
}

void WinDisplayCaptureHub::cacheDirectFrame(ID3D11Texture2D* srcTex,
                                            const CapturedFrameMetaCopy& meta,
                                            const CursorOverlay& cursor) noexcept {
    if (directCachedTex_.get() != srcTex) {
        directCachedTex_.reset(srcTex);
        if (srcTex != nullptr) srcTex->AddRef();
    }
    directCachedMeta_ = meta;
    directCachedCursor_ = cursor;
    hasDirectCachedFrame_ = true;
    directCachedNewerThanRing_ = true;
}

void WinDisplayCaptureHub::clearDirectCachedFrame() noexcept {
    directCachedTex_.reset();
    directCachedMeta_ = {};
    directCachedCursor_ = {};
    hasDirectCachedFrame_ = false;
    directCachedNewerThanRing_ = false;
}

void WinDisplayCaptureHub::publishCachedDirectToRing() noexcept {
    if (!hasDirectCachedFrame_ || !directCachedNewerThanRing_) return;
    const DXGI_FORMAT fmt = directCachedTex_
                                ? dxgiFormatForTexture(directCachedTex_.get())
                                : static_cast<DXGI_FORMAT>(directCachedMeta_.nativeFormat != 0U
                                                               ? directCachedMeta_.nativeFormat
                                                               : DXGI_FORMAT_B8G8R8A8_UNORM);
    const uint32_t w = directCachedMeta_.width > 0U ? directCachedMeta_.width
                                                    : ringWidth_.load(std::memory_order_relaxed);
    const uint32_t h = directCachedMeta_.height > 0U ? directCachedMeta_.height
                                                     : ringHeight_.load(std::memory_order_relaxed);
    if (!ownedRing_ || w != ownedRing_->width || h != ownedRing_->height ||
        fmt != ownedRing_->format) {
        std::string reallocErr;
        if (!allocateSharedRing(w, h, fmt, reallocErr)) return;
    }
    const uint32_t slotIdx = chooseVictimSlot();
    const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    if (context_ && directCachedTex_ && ownedRing_->textures[slotIdx]) {
        if (ownedRing_->textures[slotIdx].get() != directCachedTex_.get()) {
            context_->CopyResource(ownedRing_->textures[slotIdx].get(), directCachedTex_.get());
        }
        if (context4_ && ownedRing_->sharedFence) {
            (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
        }
        context_->Flush();
    }
    CapturedFrameMetaCopy payload = directCachedMeta_;
    payload.ringGeneration = ownedRing_->generation;
    payload.fenceValue = nextFence;
    payload.width = w;
    payload.height = h;
    payload.nativeFormat = static_cast<uint32_t>(fmt);
    publishSlot(slotIdx, payload);
    directCachedNewerThanRing_ = false;
    wakeConsumers();
}

bool WinDisplayCaptureHub::replayCachedFrameToDirect() noexcept {
    if (directConsumer_ == nullptr) return true;
    ID3D11Texture2D* replayTex = nullptr;
    CapturedFrameMetaCopy replayMeta{};
    CursorOverlay replayCursor{};
    bool haveReplay = false;

    if (hasDirectCachedFrame_ && (directCachedTex_ || hasCustomSource_)) {
        replayTex = directCachedTex_.get();
        replayMeta = directCachedMeta_;
        replayCursor = directCachedCursor_;
        haveReplay = true;
    } else if (latestSeq_.load(std::memory_order_relaxed) > 0ULL && ownedRing_) {
        const uint32_t idx = latestSlot_.load(std::memory_order_relaxed) % CAPTURE_HUB_RING_SLOTS;
        if (slots_[idx].seq.load(std::memory_order_relaxed) > 0ULL &&
            (ownedRing_->textures[idx] || hasCustomSource_)) {
            slots_[idx].loadPayload(replayMeta);
            replayTex = ownedRing_->textures[idx].get();
            replayCursor = latestCursorOverlay();
            cacheDirectFrame(replayTex, replayMeta, replayCursor);
            directCachedNewerThanRing_ = false;
            haveReplay = true;
        }
    }
    if (!haveReplay) return true;

    bool hasShape = false;
    if (replayCursorShape_ && cursorShapeRing_ && cursorShapeRing_->latestGeneration() > 0ULL) {
        uint64_t zeroGen = 0ULL;
        hasShape = cursorShapeRing_->copyIfNewer(zeroGen, *replayCursorShape_);
    }
    return directConsumer_->onDirectFrame(
        replayTex, replayMeta, /*freshPicture=*/true, replayCursor, hasShape,
        hasShape ? static_cast<CursorShapeKind>(replayCursorShape_->kind) : CursorShapeKind::None,
        hasShape ? replayCursorShape_->width : 0U, hasShape ? replayCursorShape_->height : 0U,
        hasShape ? replayCursorShape_->pitch : 0U,
        hasShape ? replayCursorShape_->span() : std::span<const uint8_t>{});
}

bool WinDisplayCaptureHub::tryBindDirectSingleConsumer(IDirectFrameConsumer* consumer,
                                                       HANDLE orderEvent,
                                                       std::string& errorDetail) {
    if (consumer == nullptr || (!hasGpuDevice() && !hasCustomSource_) || !directOpEvent_ ||
        !directOpDoneEvent_ || !loopExitedEvent_) {
        return false;
    }
    if (WaitForSingleObject(loopExitedEvent_.get(), 0U) == WAIT_OBJECT_0 || !running()) {
        return false;
    }
    if (publishedDirectConsumer_.load(std::memory_order_acquire) != nullptr ||
        activeSharedConsumerCount() != 0U) {
        return false;
    }
    pendingDirectConsumer_ = consumer;
    pendingDirectOrderEvent_ = orderEvent;
    pendingDirectResult_ = false;
    pendingDirectError_.clear();
    ResetEvent(directOpDoneEvent_.get());
    directOpKind_.store(static_cast<uint8_t>(DirectOpKind::Bind), std::memory_order_release);
    SetEvent(directOpEvent_.get());
    // BLK-03: wait INFINITE on {directOpDoneEvent_, loopExitedEvent_} so captureThread_
    // is guaranteed done touching pendingDirect* before we return (zero UAF / data race).
    const HANDLE waits[2] = {directOpDoneEvent_.get(), loopExitedEvent_.get()};
    const DWORD res = WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
    if (res != WAIT_OBJECT_0 || !pendingDirectResult_) {
        errorDetail = pendingDirectError_;
        return false;
    }
    return true;
}

void WinDisplayCaptureHub::unbindDirectSingleConsumer(IDirectFrameConsumer* consumer) noexcept {
    if (consumer == nullptr || !directOpEvent_ || !directOpDoneEvent_ || !loopExitedEvent_) {
        return;
    }
    if (publishedDirectConsumer_.load(std::memory_order_acquire) != consumer) {
        // If captureThread_ already cleared publishedDirectConsumer_ while exiting, wait
        // until cleanupOnThread() finishes if the loop has not yet signaled exit.
        if (!running()) { WaitForSingleObject(loopExitedEvent_.get(), INFINITE); }
        return;
    }
    if (WaitForSingleObject(loopExitedEvent_.get(), 0U) == WAIT_OBJECT_0) { return; }
    pendingDirectConsumer_ = consumer;
    pendingDirectOrderEvent_ = nullptr;
    ResetEvent(directOpDoneEvent_.get());
    directOpKind_.store(static_cast<uint8_t>(DirectOpKind::Unbind), std::memory_order_release);
    SetEvent(directOpEvent_.get());
    // BLK-03: wait INFINITE on {directOpDoneEvent_, loopExitedEvent_} so onDirectDetach()
    // is guaranteed finished before caller destroys `consumer` or closes `orderEvent`.
    const HANDLE waits[2] = {directOpDoneEvent_.get(), loopExitedEvent_.get()};
    (void)WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
}

void WinDisplayCaptureHub::demoteDirectConsumerForSharedRing() {
    if (IDirectFrameConsumer* const cur =
            publishedDirectConsumer_.load(std::memory_order_acquire)) {
        (void)cur->promoteToSharedRing();
    }
}

void WinDisplayCaptureHub::processPendingDirectOp() noexcept {
    const auto op = static_cast<DirectOpKind>(directOpKind_.load(std::memory_order_acquire));
    if (op == DirectOpKind::None) return;
    const ScopedThreadRole coldOp(ThreadRole::Background);
    if (op == DirectOpKind::Bind) {
        if (directConsumer_ == nullptr && pendingDirectConsumer_ != nullptr &&
            ((device_ && context_) || hasCustomSource_)) {
            const DisplayCaptureHubInfo hubInfo = info();
            pendingDirectResult_ = pendingDirectConsumer_->onDirectAttach(
                device_.get(), context_.get(), hubInfo, pendingDirectError_);
            if (pendingDirectResult_) {
                directConsumer_ = pendingDirectConsumer_;
                directOrderEvent_ = pendingDirectOrderEvent_;
                publishedDirectConsumer_.store(directConsumer_, std::memory_order_release);
                // BLK-04: replay cached Frame 0 immediately so static-desktop connect &
                // direct reconfigure never stall waiting for a new DXGI/WGC/VDD present!
                if (!replayCachedFrameToDirect()) {
                    directConsumer_->onDirectDetach();
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                    pendingDirectResult_ = false;
                    pendingDirectError_ = "Direct cached Frame-0 replay failed.";
                }
            }
        } else {
            pendingDirectResult_ = false;
        }
    } else if (op == DirectOpKind::Unbind) {
        if (directConsumer_ != nullptr && directConsumer_ == pendingDirectConsumer_) {
            // BLK-04: publish cached direct frame into the 4-slot shared ring BEFORE
            // detaching so promoted Stream #1 and attaching Stream #2 both see Frame 0
            // immediately even on a static desktop!
            publishCachedDirectToRing();
            directConsumer_->onDirectDetach();
            directConsumer_ = nullptr;
            directOrderEvent_ = nullptr;
            publishedDirectConsumer_.store(nullptr, std::memory_order_release);
        }
    }
    directOpKind_.store(static_cast<uint8_t>(DirectOpKind::None), std::memory_order_release);
    if (directOpDoneEvent_) SetEvent(directOpDoneEvent_.get());
}

void WinDisplayCaptureHub::wakeConsumers() noexcept {
    consumerWakePass_.enter();
    for (const auto& slot : consumerEvents_) {
        if (HANDLE ev = slot.load(std::memory_order_seq_cst); ev != nullptr) { SetEvent(ev); }
    }
    consumerWakePass_.leave();
}

uint32_t WinDisplayCaptureHub::chooseVictimSlot() const noexcept {
    uint32_t bestFree = CAPTURE_HUB_RING_SLOTS;
    uint64_t bestFreeSeq = UINT64_MAX;
    uint32_t oldestAny = 0U;
    uint64_t oldestAnySeq = UINT64_MAX;
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        const uint64_t s = slots_[i].seq.load(std::memory_order_acquire);
        if (s < oldestAnySeq) {
            oldestAnySeq = s;
            oldestAny = i;
        }
        if (slots_[i].activeReaders.load(std::memory_order_acquire) == 0U && s < bestFreeSeq) {
            bestFreeSeq = s;
            bestFree = i;
        }
    }
    return bestFree < CAPTURE_HUB_RING_SLOTS ? bestFree : oldestAny;
}

bool WinDisplayCaptureHub::acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                                             CapturedFrameMetaCopy& outMetaCopy) noexcept {
    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;
    CapturedFrameSlotMeta& slot = slots_[idx];
    // BLK-01 Dekker seq_cst store-load pair with allocateSharedRing()/releaseSharedRing().
    slot.activeReaders.fetch_add(1U, std::memory_order_seq_cst);
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = slot.seq.load(std::memory_order_seq_cst);
        if ((s1 & 1ULL) != 0ULL || s1 == 0ULL) continue;
        slot.loadPayload(outMetaCopy);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) == s1) {
            outMetaCopy.seq = s1;
            outSlotIndex = idx;
            return true;
        }
    }
    slot.activeReaders.fetch_sub(1U, std::memory_order_release);
    return false;
}

void WinDisplayCaptureHub::releaseSlot(uint32_t slotIndex) noexcept {
    if (slotIndex < CAPTURE_HUB_RING_SLOTS) {
        slots_[slotIndex].activeReaders.fetch_sub(1U, std::memory_order_release);
    }
}

void WinDisplayCaptureHub::publishSlot(uint32_t slotIdx,
                                       const CapturedFrameMetaCopy& payload) noexcept {
    CapturedFrameSlotMeta& meta = slots_[slotIdx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    meta.storePayload(payload);
    std::atomic_thread_fence(std::memory_order_release);
    meta.seq.store(nextEven, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(payload.colorSpace), std::memory_order_release);
    latestSlot_.store(slotIdx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

void WinDisplayCaptureHub::recordVirtualFrameDelivered() noexcept {
    const uint64_t prev = virtualFramesDelivered_.fetch_add(1ULL, std::memory_order_acq_rel);
    if (prev == 0ULL && onFirstVirtualFrame_) { onFirstVirtualFrame_(); }
}

void WinDisplayCaptureHub::signalFatalError(int64_t code) noexcept {
    captureErrorCode_.store(code, std::memory_order_release);
    captureFailed_.store(true, std::memory_order_release);
    if (directConsumer_ != nullptr) { directConsumer_->onDirectFatal(code); }
    wakeConsumers();
}

bool WinDisplayCaptureHub::waitStoppableMs(uint32_t ms) const noexcept {
    if (stopRequested_.load(std::memory_order_acquire)) return false;
    if (stopEvent_) {
        WaitForSingleObject(stopEvent_.get(), ms);
    } else {
        Sleep(ms);
    }
    return !stopRequested_.load(std::memory_order_acquire);
}

void WinDisplayCaptureHub::captureLoop() {
    ScopedPipelineApartment apartment;
    struct TeardownGuard {
        WinDisplayCaptureHub* self = nullptr;
        ~TeardownGuard() {
            if (self != nullptr) self->cleanupOnThread();
        }
    } teardownGuard{this};

    {
        const ScopedThreadRole coldInit(ThreadRole::Background);
        startOk_ = initializeOnThread(startError_);
        running_.store(startOk_, std::memory_order_release);
    }
    if (startDoneEvent_) SetEvent(startDoneEvent_.get());
    if (!startOk_) return;

    ScopedMmcssGames mmcss;
    const ScopedThreadRole role(ThreadRole::ScreenPicture);
    DxgiRecoveryState recovery;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        processPendingDirectOp();
        if (directConsumer_ != nullptr) {
            if (!directConsumer_->onDirectIdleTick()) {
                directConsumer_->onDirectDetach();
                directConsumer_ = nullptr;
                directOrderEvent_ = nullptr;
                publishedDirectConsumer_.store(nullptr, std::memory_order_release);
            }
        }

        // 1. SatelliteDisplay Protocol 1.2 zero-copy virtual frame ring path.
        if (virtualRing_ != nullptr) {
            const satdisplay::RingEnd ringEnd = virtualRing_->end();
            if (ringEnd != satdisplay::RingEnd::Live) {
                signalFatalError(static_cast<int64_t>(ringEnd));
                break;
            }
            if (!ownedRing_ || virtualRing_->width() != ownedRing_->width ||
                virtualRing_->height() != ownedRing_->height ||
                virtualRing_->format() != ownedRing_->format) {
                std::string reallocErr;
                if (!allocateSharedRing(virtualRing_->width(), virtualRing_->height(),
                                        virtualRing_->format(), reallocErr)) {
                    signalFatalError(static_cast<int64_t>(E_FAIL));
                    break;
                }
            }
            const uint32_t slotIdx = chooseVictimSlot();
            const std::optional<satdisplay::FrameSlot> taken =
                virtualRing_->take(*context_.get(), *ownedRing_->textures[slotIdx].get());
            if (!taken) {
                HANDLE waits[4] = {stopEvent_.get(), directOpEvent_.get(),
                                   virtualRing_->frameEvent(), directOrderEvent_};
                const DWORD waitCount = directOrderEvent_ != nullptr ? 4U : 3U;
                const DWORD res = WaitForMultipleObjects(waitCount, waits, FALSE, INFINITE);
                if (res == WAIT_OBJECT_0) break;
                continue;
            }

            CapturedFrameMetaCopy payload;
            payload.ringGeneration = ownedRing_->generation;
            payload.capturedAtSteadyNs = steadyNowNs();
            payload.width = virtualRing_->width();
            payload.height = virtualRing_->height();
            payload.nativeFormat = static_cast<uint32_t>(virtualRing_->format());
            payload.rotation = DisplayRotation::Identity;
            payload.colorSpace = colorSpaceForRing(virtualRing_->format(), taken->colorSpace);
            payload.sdrWhiteNits = taken->sdrWhiteNits > 0U
                                       ? static_cast<float>(taken->sdrWhiteNits)
                                       : DEFAULT_SDR_WHITE_NITS;
            payload.peakNits =
                taken->peakNits > 0U ? static_cast<float>(taken->peakNits) : DEFAULT_HDR_PEAK_NITS;
            payload.cursorEmbedded = false;

            if (directConsumer_ != nullptr) {
                colorSpace_.store(static_cast<uint8_t>(payload.colorSpace),
                                  std::memory_order_release);
                cacheDirectFrame(ownedRing_->textures[slotIdx].get(), payload, CursorOverlay{});
                const bool ok = directConsumer_->onDirectFrame(
                    ownedRing_->textures[slotIdx].get(), payload, true, CursorOverlay{}, false,
                    CursorShapeKind::None, 0U, 0U, 0U, {});
                recordVirtualFrameDelivered();
                if (!ok) {
                    directConsumer_->onDirectDetach();
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                }
                continue;
            }

            const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
            if (context4_ && ownedRing_->sharedFence) {
                (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
            }
            context_->Flush();
            payload.fenceValue = nextFence;

            publishSlot(slotIdx, payload);
            recordVirtualFrameDelivered();
            wakeConsumers();
            continue;
        }

        // 2. Windows.Graphics.Capture fallback path (Item 4).
        if (source_->usingWgc()) {
            const WgcAcquiredFrame acq = source_->acquireWgc();
            if (stopRequested_.load(std::memory_order_acquire)) break;
            if (acq.fatal) {
                signalFatalError(acq.errorCode != 0 ? acq.errorCode : static_cast<int64_t>(E_FAIL));
                break;
            }
            if (!acq.hasFrame || (acq.gpuTexture == nullptr && !hasCustomSource_)) {
                HANDLE waits[4] = {stopEvent_.get(), directOpEvent_.get(), wgcFrameEvent_.get(),
                                   directOrderEvent_};
                const DWORD waitCount = directOrderEvent_ != nullptr ? 4U : 3U;
                const DWORD res = WaitForMultipleObjects(waitCount, waits, FALSE, 16U);
                if (res == WAIT_OBJECT_0) break;
                continue;
            }
            const DXGI_FORMAT srcFmt = acq.gpuTexture != nullptr
                                           ? dxgiFormatForTexture(acq.gpuTexture)
                                           : DXGI_FORMAT_B8G8R8A8_UNORM;
            const uint32_t w =
                acq.width > 0U ? acq.width : ringWidth_.load(std::memory_order_relaxed);
            const uint32_t h =
                acq.height > 0U ? acq.height : ringHeight_.load(std::memory_order_relaxed);

            CapturedFrameMetaCopy payload;
            payload.capturedAtSteadyNs =
                acq.capturedAt != std::chrono::steady_clock::time_point{}
                    ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                acq.capturedAt.time_since_epoch())
                                                .count())
                    : steadyNowNs();
            payload.width = w;
            payload.height = h;
            payload.nativeFormat = static_cast<uint32_t>(srcFmt);
            payload.rotation = DisplayRotation::Identity;
            payload.colorSpace = CaptureColorSpace::SdrBgra8;
            payload.sdrWhiteNits = DEFAULT_SDR_WHITE_NITS;
            payload.peakNits = DEFAULT_HDR_PEAK_NITS;
            payload.cursorEmbedded = true;

            if (directConsumer_ != nullptr && (acq.gpuTexture != nullptr || hasCustomSource_)) {
                cacheDirectFrame(acq.gpuTexture, payload, CursorOverlay{});
                const bool ok =
                    directConsumer_->onDirectFrame(acq.gpuTexture, payload, true, CursorOverlay{},
                                                   false, CursorShapeKind::None, 0U, 0U, 0U, {});
                if (startSpec_.kind == DisplaySourceKind::Virtual) recordVirtualFrameDelivered();
                if (!ok) {
                    directConsumer_->onDirectDetach();
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                }
                continue;
            }

            if (!ownedRing_ || w != ownedRing_->width || h != ownedRing_->height ||
                srcFmt != ownedRing_->format) {
                std::string reallocErr;
                if (!allocateSharedRing(w, h, srcFmt, reallocErr)) {
                    signalFatalError(static_cast<int64_t>(E_FAIL));
                    break;
                }
            }
            const uint32_t slotIdx = chooseVictimSlot();
            const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
            if (context_ && acq.gpuTexture != nullptr && ownedRing_->textures[slotIdx]) {
                context_->CopyResource(ownedRing_->textures[slotIdx].get(), acq.gpuTexture);
                if (context4_ && ownedRing_->sharedFence) {
                    (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
                }
                context_->Flush();
            }
            payload.ringGeneration = ownedRing_->generation;
            payload.fenceValue = nextFence;

            publishSlot(slotIdx, payload);
            if (startSpec_.kind == DisplaySourceKind::Virtual) recordVirtualFrameDelivered();
            wakeConsumers();
            continue;
        }

        // 3. Physical / DXGI virtual Desktop Duplication path with full DxgiRecoveryState (Item 5).
        const DxgiAcquiredFrame acq = source_->acquireDxgi(4U);
        if (stopRequested_.load(std::memory_order_acquire)) break;

        const DxgiRecoveryDecision dec = recovery.onEvent(acq.event);
        if (dec.blockedChanged) {
            captureBlocked_.store(dec.blocked, std::memory_order_release);
            if (directConsumer_ != nullptr) { directConsumer_->onDirectBlocked(dec.blocked); }
            wakeConsumers();
        }
        if (dec.supportChanged && onSupportChanged_) { onSupportChanged_(); }

        if (acq.event == DxgiEvent::FrameAcquired) {
            cursorX_.store(acq.cursor.x, std::memory_order_relaxed);
            cursorY_.store(acq.cursor.y, std::memory_order_relaxed);
            cursorWidth_.store(acq.cursorShapeWidth, std::memory_order_relaxed);
            cursorHeight_.store(acq.cursorShapeHeight, std::memory_order_relaxed);
            cursorKind_.store(static_cast<uint8_t>(acq.cursorShapeKind), std::memory_order_relaxed);
            cursorVisible_.store(acq.cursor.visible ? 1U : 0U, std::memory_order_release);
            if (acq.cursorShapeChanged && !acq.cursorShapeBytes.empty() && cursorShapeRing_) {
                (void)cursorShapeRing_->publish(static_cast<uint8_t>(acq.cursorShapeKind),
                                                acq.cursorShapeWidth, acq.cursorShapeHeight,
                                                acq.cursorShapePitch, acq.cursorShapeBytes);
            }
            cursorPoseGen_.fetch_add(1ULL, std::memory_order_release);

            ICursorSink* const curSink = cursorSink_.load(std::memory_order_acquire);
            if (curSink != nullptr) {
                CursorUpdate cu;
                cu.seq = ++cursorSeq_;
                cu.displayKey = displayKey_;
                cu.x = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.x, 0, 65535));
                cu.y = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.y, 0, 65535));
                cu.width = static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeWidth, 65535U));
                cu.height =
                    static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeHeight, 65535U));
                cu.visible = acq.cursor.visible;
                cu.shapeChanged = acq.cursorShapeChanged;
                if (acq.cursorShapeChanged && acq.cursorShapeKind == CursorShapeKind::Color) {
                    cu.rgbaShape = acq.cursorShapeBytes;
                }
                curSink->onCursor(cu);
            }

            // Section 5.2 single-consumer same-device zero-copy fast path:
            // Zero CopyResource, zero ID3D11Fence, zero cross-thread wakeup!
            if (directConsumer_ != nullptr) {
                if (acq.gpuTexture != nullptr || hasCustomSource_) {
                    const DXGI_FORMAT srcFmt = acq.gpuTexture != nullptr
                                                   ? dxgiFormatForTexture(acq.gpuTexture)
                                                   : DXGI_FORMAT_B8G8R8A8_UNORM;
                    CapturedFrameMetaCopy payload;
                    payload.capturedAtSteadyNs =
                        acq.capturedAt != std::chrono::steady_clock::time_point{}
                            ? static_cast<uint64_t>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      acq.capturedAt.time_since_epoch())
                                      .count())
                            : steadyNowNs();
                    payload.width =
                        acq.width > 0U ? acq.width : ringWidth_.load(std::memory_order_relaxed);
                    payload.height =
                        acq.height > 0U ? acq.height : ringHeight_.load(std::memory_order_relaxed);
                    payload.nativeFormat = static_cast<uint32_t>(srcFmt);
                    payload.rotation = acq.rotation;
                    payload.colorSpace = acq.colorSpace;
                    payload.sdrWhiteNits = acq.sdrWhiteNits;
                    payload.peakNits = acq.peakNits;
                    payload.cursorEmbedded = !startSpec_.cursorChannel;
                    colorSpace_.store(static_cast<uint8_t>(payload.colorSpace),
                                      std::memory_order_release);
                    cacheDirectFrame(acq.gpuTexture, payload, acq.cursor);
                    const bool ok = directConsumer_->onDirectFrame(
                        acq.gpuTexture, payload, acq.freshPicture, acq.cursor,
                        acq.cursorShapeChanged, acq.cursorShapeKind, acq.cursorShapeWidth,
                        acq.cursorShapeHeight, acq.cursorShapePitch, acq.cursorShapeBytes);
                    if (startSpec_.kind == DisplaySourceKind::Virtual) {
                        recordVirtualFrameDelivered();
                    }
                    if (!ok) {
                        directConsumer_->onDirectDetach();
                        directConsumer_ = nullptr;
                        directOrderEvent_ = nullptr;
                        publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                    }
                }
                continue;
            }

            if (curSink != nullptr && !acq.freshPicture) {
                // ERR-R4-06: wake embedded-cursor (!cursorChannel) sibling pipelines on
                // cursor-only DXGI updates while keeping cursor-channel viewers zero-work.
                if (embeddedCursorConsumers_.load(std::memory_order_acquire) > 0U) {
                    wakeConsumers();
                }
                continue;
            }
            if (curSink == nullptr && !acq.freshPicture) {
                if (embeddedCursorConsumers_.load(std::memory_order_acquire) > 0U &&
                    latestSeq_.load(std::memory_order_acquire) != 0ULL) {
                    wakeConsumers();
                    continue;
                }
            }

            if (acq.gpuTexture == nullptr && !hasCustomSource_) continue;

            const DXGI_FORMAT srcFmt = acq.gpuTexture != nullptr
                                           ? dxgiFormatForTexture(acq.gpuTexture)
                                           : DXGI_FORMAT_B8G8R8A8_UNORM;
            const uint32_t w =
                acq.width > 0U ? acq.width : ringWidth_.load(std::memory_order_relaxed);
            const uint32_t h =
                acq.height > 0U ? acq.height : ringHeight_.load(std::memory_order_relaxed);
            if (!ownedRing_ || w != ownedRing_->width || h != ownedRing_->height ||
                srcFmt != ownedRing_->format) {
                std::string reallocErr;
                if (!allocateSharedRing(w, h, srcFmt, reallocErr)) {
                    signalFatalError(static_cast<int64_t>(E_FAIL));
                    break;
                }
            }

            const uint32_t slotIdx = chooseVictimSlot();
            const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
            if (context_ && acq.gpuTexture != nullptr && ownedRing_->textures[slotIdx]) {
                context_->CopyResource(ownedRing_->textures[slotIdx].get(), acq.gpuTexture);
                if (context4_ && ownedRing_->sharedFence) {
                    (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
                }
                context_->Flush();
            }

            CapturedFrameMetaCopy payload;
            payload.ringGeneration = ownedRing_->generation;
            payload.fenceValue = nextFence;
            payload.capturedAtSteadyNs =
                acq.capturedAt != std::chrono::steady_clock::time_point{}
                    ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                acq.capturedAt.time_since_epoch())
                                                .count())
                    : steadyNowNs();
            payload.width = w;
            payload.height = h;
            payload.nativeFormat = static_cast<uint32_t>(srcFmt);
            payload.rotation = acq.rotation;
            payload.colorSpace = acq.colorSpace;
            payload.sdrWhiteNits = acq.sdrWhiteNits;
            payload.peakNits = acq.peakNits;
            payload.cursorEmbedded = !startSpec_.cursorChannel;

            publishSlot(slotIdx, payload);
            if (startSpec_.kind == DisplaySourceKind::Virtual) recordVirtualFrameDelivered();
            wakeConsumers();
            continue;
        }

        if (acq.event == DxgiEvent::TimeoutNoUpdate) continue;

        DxgiActionKind pendingAction = dec.action;
        uint32_t pendingBackoffMs = dec.backoffMs;

        if (pendingAction == DxgiActionKind::ReacquireDuplication) {
            if (pendingBackoffMs > 0U && !waitStoppableMs(pendingBackoffMs)) break;
            std::string err;
            int64_t code = 0;
            if (!source_->reacquireDuplication(err, code)) {
                if (code == static_cast<int64_t>(DXGI_ERROR_DEVICE_REMOVED) ||
                    code == static_cast<int64_t>(DXGI_ERROR_DEVICE_RESET)) {
                    const DxgiRecoveryDecision remDec = recovery.onEvent(DxgiEvent::DeviceRemoved);
                    if (remDec.action == DxgiActionKind::FailCapture) {
                        signalFatalError(code);
                        break;
                    }
                    if (remDec.action == DxgiActionKind::RecreateDevice) {
                        pendingAction = DxgiActionKind::RecreateDevice;
                        pendingBackoffMs = remDec.backoffMs;
                    }
                }
            }
            if (pendingAction == DxgiActionKind::ReacquireDuplication) continue;
        }

        if (pendingAction == DxgiActionKind::RecreateDevice) {
            const ScopedThreadRole coldRole(ThreadRole::Background);
            if (pendingBackoffMs > 0U && !waitStoppableMs(pendingBackoffMs)) break;
            std::string err;
            int64_t code = 0;
            IDirectFrameConsumer* const savedDirect = directConsumer_;
            if (savedDirect != nullptr) { savedDirect->onDirectDetach(); }
            clearDirectCachedFrame();
            releaseSharedRing();
            context4_.reset();
            device5_.reset();
            context_.reset();
            device_.reset();
            if (!source_->recreateDevice(err, code)) {
                // BLK-03: signalFatalError() BEFORE clearing directConsumer_ so
                // savedDirect->onDirectFatal() notifies sink_->onFailed() cleanly!
                signalFatalError(code != 0 ? code : static_cast<int64_t>(E_FAIL));
                if (savedDirect != nullptr) {
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                }
                break;
            }
            device_.reset(source_->device());
            if (device_) device_->AddRef();
            context_.reset(source_->context());
            if (context_) context_->AddRef();
            upgradeDeviceInterfaces();
            const WinDisplaySnapshot& disp = source_->display();
            refreshHz_.store(disp.refreshHz > 0U ? disp.refreshHz : 60U, std::memory_order_release);
            adapterLuidLow_.store(disp.displayAdapter.luidLow, std::memory_order_release);
            adapterLuidHigh_.store(disp.displayAdapter.luidHigh, std::memory_order_release);
            adapterDeviceId_.store(disp.displayAdapter.deviceId, std::memory_order_release);
            publishMasteringMetadata(disp.masteringMetadata);
            const uint32_t w = disp.width > 0U ? disp.width : 1920U;
            const uint32_t h = disp.height > 0U ? disp.height : 1080U;
            if (!allocateSharedRing(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, err)) {
                signalFatalError(static_cast<int64_t>(E_FAIL));
                if (savedDirect != nullptr) {
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                }
                break;
            }
            if (savedDirect != nullptr) {
                std::string reattachErr;
                if (!savedDirect->onDirectAttach(device_.get(), context_.get(), info(),
                                                 reattachErr)) {
                    signalFatalError(static_cast<int64_t>(E_FAIL));
                    directConsumer_ = nullptr;
                    directOrderEvent_ = nullptr;
                    publishedDirectConsumer_.store(nullptr, std::memory_order_release);
                    break;
                }
            }
            wakeConsumers();
            continue;
        }

        if (pendingAction == DxgiActionKind::SwitchToWgc) {
            const ScopedThreadRole coldRole(ThreadRole::Background);
            std::string err;
            int64_t code = 0;
            if (!source_->switchToWgc(err, code)) {
                signalFatalError(acq.errorCode != 0 ? acq.errorCode : code);
                break;
            }
            continue;
        }

        if (pendingAction == DxgiActionKind::FailCapture) {
            signalFatalError(acq.errorCode != 0 ? acq.errorCode : static_cast<int64_t>(E_FAIL));
            break;
        }
    }
}

} // namespace satellite::screen::win

#endif
