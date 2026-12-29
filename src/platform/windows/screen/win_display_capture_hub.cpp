// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_display_capture_hub.h"

#include "core/tracked_mutex.h"

#include <algorithm>
#include <chrono>

namespace satellite::screen::win {

namespace {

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

bool WinDisplayCaptureHub::start(const DisplayCaptureHubStart& spec, std::string& errorDetail) {
    stop();
    startSpec_ = spec;
    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_) {
        errorDetail = "Failed to create WinDisplayCaptureHub stop event.";
        return false;
    }

    int64_t errCode = 0;
    uint32_t initW = 1920U;
    uint32_t initH = 1080U;
    CaptureColorSpace initCs = CaptureColorSpace::SdrBgra8;

    if (spec.kind == DisplaySourceKind::Virtual &&
        (spec.virtualRingOpaque != nullptr ||
         (vddPool_ != nullptr && spec.virtualLeaseId != 0ULL))) {
        const WinDisplaySnapshot primary = probePrimaryDisplay();
        if (!createD3D11DeviceForAdapterLuid(primary.displayAdapter.luidLow,
                                             primary.displayAdapter.luidHigh, d3d11Mod_, device_,
                                             context_, errorDetail, errCode)) {
            return false;
        }
        if (spec.virtualRingOpaque != nullptr) {
            virtualRing_ = static_cast<satdisplay::RingReader*>(spec.virtualRingOpaque);
        } else {
            // DWM may take a few hundred ms after IOCTL_CREATE to bind a swapchain; retry 15x40ms.
            for (int attempt = 0; attempt < 15; ++attempt) {
                std::string ringErr;
                ownedVirtualRing_ =
                    vddPool_->openFrameRing(spec.virtualLeaseId, *device_.get(), ringErr);
                if (ownedVirtualRing_) break;
                if (WaitForSingleObject(stopEvent_.get(), 40U) == WAIT_OBJECT_0) break;
            }
            virtualRing_ = ownedVirtualRing_.get();
        }
        if (virtualRing_ != nullptr) {
            sourceId_ = spec.sourceId;
            displayKey_ = displayKeyFromId(sourceId_);
            initW = virtualRing_->width() > 0U ? virtualRing_->width() : 1920U;
            initH = virtualRing_->height() > 0U ? virtualRing_->height() : 1080U;
            refreshHz_ = primary.refreshHz > 0U ? primary.refreshHz : 60U;
            adapterLuidLow_ = primary.displayAdapter.luidLow;
            adapterLuidHigh_ = primary.displayAdapter.luidHigh;
        } else {
            // Release temporary D3D11 device before falling through to DXGI capture.
            context_.reset();
            device_.reset();
            d3d11Mod_.reset();
        }
    }
    if (virtualRing_ == nullptr) {
        const std::string dxgiTargetId =
            !spec.captureDisplayId.empty() ? spec.captureDisplayId : spec.sourceId;
        const bool strictTarget = (spec.kind == DisplaySourceKind::Virtual) ||
                                  (!dxgiTargetId.empty() && dxgiTargetId != "primary");
        bool dxgiOk = false;
        const int maxAttempts = (spec.kind == DisplaySourceKind::Virtual) ? 15 : 1;
        for (int attempt = 0; attempt < maxAttempts; ++attempt) {
            if (dxgi_.initialize(errorDetail, errCode, dxgiTargetId, strictTarget)) {
                dxgiOk = true;
                break;
            }
            if (attempt + 1 < maxAttempts &&
                WaitForSingleObject(stopEvent_.get(), 40U) == WAIT_OBJECT_0) {
                break;
            }
        }
        if (!dxgiOk) { return false; }
        device_.reset(dxgi_.device());
        if (device_) device_->AddRef();
        context_.reset(dxgi_.context());
        if (context_) context_->AddRef();
        const WinDisplaySnapshot& disp = dxgi_.display();
        sourceId_ = spec.sourceId.empty() ? disp.displayId : spec.sourceId;
        displayKey_ = displayKeyFromId(sourceId_);
        initW = disp.width > 0U ? disp.width : 1920U;
        initH = disp.height > 0U ? disp.height : 1080U;
        refreshHz_ = disp.refreshHz > 0U ? disp.refreshHz : 60U;
        initCs = disp.colorSpace;
        adapterLuidLow_ = disp.displayAdapter.luidLow;
        adapterLuidHigh_ = disp.displayAdapter.luidHigh;
    }
    colorSpace_.store(static_cast<uint8_t>(initCs), std::memory_order_release);

    // Upgrade to ID3D11Device5 / ID3D11DeviceContext4 for cross-device ID3D11Fence
    // synchronization (falls back cleanly to context->Flush() on Win10 < 1703).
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

    const DXGI_FORMAT initFmt =
        virtualRing_ != nullptr ? virtualRing_->format() : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (!allocateSharedRing(initW, initH, initFmt, errorDetail)) {
        stop();
        return false;
    }

    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    captureThread_ = std::thread(&WinDisplayCaptureHub::captureLoop, this);
    return true;
}

void WinDisplayCaptureHub::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) SetEvent(stopEvent_.get());
    wakeConsumers();
    if (captureThread_.joinable()) captureThread_.join();
    running_.store(false, std::memory_order_release);
    publishedCursorShape_.store(nullptr, std::memory_order_seq_cst);
    waitPassClear(cursorShapePass_);
    ownedCursorShape_.reset();
    releaseSharedRing();
    for (auto& slot : consumerEvents_) slot.store(nullptr, std::memory_order_seq_cst);
    dxgi_.shutdown();
    virtualRing_ = nullptr;
    ownedVirtualRing_.reset();
    context4_.reset();
    device5_.reset();
    context_.reset();
    device_.reset();
    d3d11Mod_.reset();
    stopEvent_.reset();
}

bool WinDisplayCaptureHub::copyCursorShapeIfNewer(uint64_t& lastGen, SharedCursorShape& out) const {
    const uint64_t curGen = cursorShapeGen_.load(std::memory_order_acquire);
    if (curGen == 0ULL || curGen == lastGen) { return false; }
    cursorShapePass_.enter();
    const SharedCursorShape* const shape = publishedCursorShape_.load(std::memory_order_seq_cst);
    bool copied = false;
    if (shape != nullptr && shape->generation != lastGen) {
        out = *shape;
        lastGen = shape->generation;
        copied = true;
    }
    cursorShapePass_.leave();
    return copied;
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

DisplayCaptureHubInfo WinDisplayCaptureHub::info() const {
    DisplayCaptureHubInfo out;
    out.sourceId = sourceId_;
    out.displayKey = displayKey_;
    out.surfaceKind = CapturedSurfaceKind::WinD3D11SharedNtHandle;
    out.generation = generation_.load(std::memory_order_acquire);
    out.width = ringWidth_.load(std::memory_order_acquire);
    out.height = ringHeight_.load(std::memory_order_acquire);
    out.refreshHz = refreshHz_;
    out.colorSpace = static_cast<CaptureColorSpace>(colorSpace_.load(std::memory_order_acquire));
    out.adapterLuidLow = adapterLuidLow_;
    out.adapterLuidHigh = adapterLuidHigh_;
    return out;
}

bool WinDisplayCaptureHub::allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                                              std::string& errorDetail) noexcept {
    if (!device_ || width == 0U || height == 0U) return false;

    auto next = std::make_unique<RingBundle>();
    next->width = width;
    next->height = height;
    next->format = format;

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
        hr = rawTex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&rawRes1));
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
        if (SUCCEEDED(device5_->CreateFence(0ULL, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence),
                                            reinterpret_cast<void**>(&rawFence))) &&
            rawFence != nullptr) {
            next->sharedFence.reset(rawFence);
            HANDLE fenceNt = nullptr;
            // Same numeric value as GENERIC_ALL (0x10000000), spelled without MinGW's
            // lowercase-l __MSABI_LONG expansion (cert-dcl16-c).
            constexpr DWORD kFenceGenericAll = 0x10000000UL;
            if (SUCCEEDED(next->sharedFence->CreateSharedHandle(nullptr, kFenceGenericAll, nullptr,
                                                                &fenceNt)) &&
                fenceNt != nullptr) {
                next->sharedFenceHandle.reset(fenceNt);
            }
        }
    }

    const uint64_t newGen = generation_.load(std::memory_order_relaxed) + 1ULL;
    next->generation = newGen;

    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
    }

    // Publish the new ring via Dekker seq_cst + PassCount retirement so any
    // concurrent duplicateRingHandles() sees either the live old ring or the live new ring.
    std::unique_ptr<RingBundle> retired = std::move(ownedRing_);
    ownedRing_ = std::move(next);
    publishedRing_.store(ownedRing_.get(), std::memory_order_seq_cst);
    ringWidth_.store(width, std::memory_order_release);
    ringHeight_.store(height, std::memory_order_release);
    ringFormat_.store(static_cast<uint32_t>(format), std::memory_order_release);
    generation_.store(newGen, std::memory_order_release);
    if (retired) waitPassClear(ringDupPass_);
    return true;
}

void WinDisplayCaptureHub::releaseSharedRing() noexcept {
    publishedRing_.store(nullptr, std::memory_order_seq_cst);
    waitPassClear(ringDupPass_);
    ownedRing_.reset();
}

bool WinDisplayCaptureHub::duplicateRingHandles(SharedRingHandles& out) const noexcept {
    out = {};
    ringDupPass_.enter();
    const RingBundle* const ring = publishedRing_.load(std::memory_order_seq_cst);
    if (ring == nullptr || ring->generation == 0ULL) {
        ringDupPass_.leave();
        return false;
    }
    const HANDLE self = GetCurrentProcess();
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        if (!ring->textureHandles[i] ||
            DuplicateHandle(self, ring->textureHandles[i].get(), self, &out.textureHandles[i], 0U,
                            FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
            for (size_t j = 0U; j < i; ++j) {
                if (out.textureHandles[j] != nullptr) CloseHandle(out.textureHandles[j]);
                out.textureHandles[j] = nullptr;
            }
            ringDupPass_.leave();
            return false;
        }
    }
    if (ring->sharedFenceHandle) {
        (void)DuplicateHandle(self, ring->sharedFenceHandle.get(), self, &out.fenceHandle, 0U,
                              FALSE, DUPLICATE_SAME_ACCESS);
    }
    out.generation = ring->generation;
    out.width = ring->width;
    out.height = ring->height;
    out.format = ring->format;
    out.adapterLuidLow = adapterLuidLow_;
    out.adapterLuidHigh = adapterLuidHigh_;
    ringDupPass_.leave();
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

void WinDisplayCaptureHub::wakeConsumers() noexcept {
    consumerWakePass_.enter();
    for (const auto& slot : consumerEvents_) {
        if (HANDLE ev = slot.load(std::memory_order_seq_cst); ev != nullptr) { SetEvent(ev); }
    }
    consumerWakePass_.leave();
}

uint32_t WinDisplayCaptureHub::chooseVictimSlot() const noexcept {
    // Prefer an uncontested slot with the oldest sequence; never block capture on a slow reader.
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
    slot.activeReaders.fetch_add(1U, std::memory_order_acq_rel);
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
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

void WinDisplayCaptureHub::captureLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (virtualRing_ != nullptr) {
            if (virtualRing_->end() != satdisplay::RingEnd::Live) { break; }
            const uint32_t slotIdx = chooseVictimSlot();
            if (!ownedRing_ || virtualRing_->width() != ownedRing_->width ||
                virtualRing_->height() != ownedRing_->height ||
                virtualRing_->format() != ownedRing_->format) {
                std::string reallocErr;
                if (!allocateSharedRing(virtualRing_->width(), virtualRing_->height(),
                                        virtualRing_->format(), reallocErr)) {
                    break;
                }
            }
            const std::optional<satdisplay::FrameSlot> taken =
                virtualRing_->take(*context_.get(), *ownedRing_->textures[slotIdx].get());
            if (!taken) {
                const HANDLE waits[2] = {stopEvent_.get(), virtualRing_->frameEvent()};
                const DWORD res = WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
                if (res == WAIT_OBJECT_0) break;
                continue;
            }

            const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
            if (context4_ && ownedRing_->sharedFence) {
                (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
            }
            context_->Flush();

            CapturedFrameMetaCopy payload;
            payload.fenceValue = nextFence;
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
            wakeConsumers();
            continue;
        }

        // Physical DXGI Desktop Duplication path.
        const DxgiAcquiredFrame acq = dxgi_.acquire(16U);
        if (stopRequested_.load(std::memory_order_acquire)) break;
        if (acq.event == DxgiEvent::AccessLost) {
            std::string err;
            int64_t code = 0;
            if (!dxgi_.reacquireDuplication(err, code)) {
                WaitForSingleObject(stopEvent_.get(), 100U);
            }
            continue;
        }
        if (acq.event != DxgiEvent::FrameAcquired) continue;

        // Publish lock-free cursor pose + PassCount-guarded shape for GPU compositing
        // on non-cursor-channel pipelines (Cast / legacy viewers, M-3).
        cursorX_.store(acq.cursor.x, std::memory_order_relaxed);
        cursorY_.store(acq.cursor.y, std::memory_order_relaxed);
        cursorWidth_.store(acq.cursorShapeWidth, std::memory_order_relaxed);
        cursorHeight_.store(acq.cursorShapeHeight, std::memory_order_relaxed);
        cursorKind_.store(static_cast<uint8_t>(acq.cursorShapeKind), std::memory_order_relaxed);
        cursorVisible_.store(acq.cursor.visible ? 1U : 0U, std::memory_order_release);
        if (acq.cursorShapeChanged && !acq.cursorShapeBytes.empty()) {
            auto nextShape = std::make_unique<SharedCursorShape>();
            nextShape->generation = cursorShapeGen_.load(std::memory_order_relaxed) + 1ULL;
            nextShape->kind = acq.cursorShapeKind;
            nextShape->width = acq.cursorShapeWidth;
            nextShape->height = acq.cursorShapeHeight;
            nextShape->pitch = acq.cursorShapePitch;
            nextShape->bytes.assign(acq.cursorShapeBytes.begin(), acq.cursorShapeBytes.end());
            publishedCursorShape_.store(nextShape.get(), std::memory_order_seq_cst);
            waitPassClear(cursorShapePass_);
            ownedCursorShape_ = std::move(nextShape);
            cursorShapeGen_.store(ownedCursorShape_->generation, std::memory_order_release);
        }

        if (ICursorSink* const curSink = cursorSink_.load(std::memory_order_acquire)) {
            CursorUpdate cu;
            cu.seq = ++cursorSeq_;
            cu.displayKey = displayKey_;
            cu.x = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.x, 0, 65535));
            cu.y = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.y, 0, 65535));
            cu.width = static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeWidth, 65535U));
            cu.height = static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeHeight, 65535U));
            cu.visible = acq.cursor.visible;
            cu.shapeChanged = acq.cursorShapeChanged;
            if (acq.cursorShapeChanged && acq.cursorShapeKind == CursorShapeKind::Color) {
                cu.rgbaShape = acq.cursorShapeBytes;
            }
            curSink->onCursor(cu);
            if (!acq.freshPicture) continue;
        }
        if (acq.gpuTexture == nullptr) continue;

        const DXGI_FORMAT srcFmt = dxgiFormatForTexture(acq.gpuTexture);
        if (!ownedRing_ || acq.width != ownedRing_->width || acq.height != ownedRing_->height ||
            srcFmt != ownedRing_->format) {
            std::string reallocErr;
            if (!allocateSharedRing(acq.width, acq.height, srcFmt, reallocErr)) continue;
        }

        const uint32_t slotIdx = chooseVictimSlot();
        context_->CopyResource(ownedRing_->textures[slotIdx].get(), acq.gpuTexture);
        const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
        if (context4_ && ownedRing_->sharedFence) {
            (void)context4_->Signal(ownedRing_->sharedFence.get(), nextFence);
        }
        context_->Flush();

        CapturedFrameMetaCopy payload;
        payload.fenceValue = nextFence;
        payload.capturedAtSteadyNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(acq.capturedAt.time_since_epoch())
                .count());
        payload.width = acq.width;
        payload.height = acq.height;
        payload.nativeFormat = static_cast<uint32_t>(srcFmt);
        payload.rotation = acq.rotation;
        payload.colorSpace = acq.colorSpace;
        payload.sdrWhiteNits = acq.sdrWhiteNits;
        payload.peakNits = acq.peakNits;
        payload.cursorEmbedded = !startSpec_.cursorChannel;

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
        wakeConsumers();
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::win

#endif
