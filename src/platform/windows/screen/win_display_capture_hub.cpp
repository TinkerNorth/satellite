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

} // namespace

bool WinDisplayCaptureHub::start(const DisplayCaptureHubStart& spec, std::string& errorDetail) {
    stop();
    startSpec_ = spec;
    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    frameEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!stopEvent_ || !frameEvent_) {
        errorDetail = "Failed to create WinDisplayCaptureHub events.";
        return false;
    }

    int64_t errCode = 0;
    if (spec.kind == DisplaySourceKind::Virtual && spec.virtualRingOpaque != nullptr) {
        virtualRing_ = static_cast<satdisplay::RingReader*>(spec.virtualRingOpaque);
        const WinDisplaySnapshot primary = probePrimaryDisplay();
        if (!createD3D11DeviceForAdapterLuid(primary.displayAdapter.luidLow,
                                             primary.displayAdapter.luidHigh, d3d11Mod_, device_,
                                             context_, errorDetail, errCode)) {
            return false;
        }
        info_.sourceId = spec.sourceId;
        info_.displayKey = displayKeyFromId(spec.sourceId);
        info_.surfaceKind = CapturedSurfaceKind::WinD3D11SharedNtHandle;
        info_.width = virtualRing_->width();
        info_.height = virtualRing_->height();
        info_.refreshHz = primary.refreshHz > 0U ? primary.refreshHz : 60U;
        info_.adapterLuidLow = primary.displayAdapter.luidLow;
        info_.adapterLuidHigh = primary.displayAdapter.luidHigh;
    } else {
        virtualRing_ = nullptr;
        if (!dxgi_.initialize(errorDetail, errCode, spec.sourceId)) { return false; }
        device_.reset(dxgi_.device());
        if (device_) device_->AddRef();
        context_.reset(dxgi_.context());
        if (context_) context_->AddRef();
        const WinDisplaySnapshot& disp = dxgi_.display();
        info_.sourceId = spec.sourceId.empty() ? disp.displayId : spec.sourceId;
        info_.displayKey = displayKeyFromId(info_.sourceId);
        info_.surfaceKind = CapturedSurfaceKind::WinD3D11SharedNtHandle;
        info_.width = disp.width;
        info_.height = disp.height;
        info_.refreshHz = disp.refreshHz > 0U ? disp.refreshHz : 60U;
        info_.colorSpace = disp.colorSpace;
        info_.adapterLuidLow = disp.displayAdapter.luidLow;
        info_.adapterLuidHigh = disp.displayAdapter.luidHigh;
    }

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

    const uint32_t initW = info_.width > 0U ? info_.width : 1920U;
    const uint32_t initH = info_.height > 0U ? info_.height : 1080U;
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
    if (captureThread_.joinable()) captureThread_.join();
    running_.store(false, std::memory_order_release);
    releaseSharedRing();
    dxgi_.shutdown();
    virtualRing_ = nullptr;
    context4_.reset();
    device5_.reset();
    context_.reset();
    device_.reset();
    d3d11Mod_.reset();
    frameEvent_.reset();
    stopEvent_.reset();
}

DisplayCaptureHubInfo WinDisplayCaptureHub::info() const noexcept {
    DisplayCaptureHubInfo out = info_;
    out.generation = generation_.load(std::memory_order_acquire);
    out.width = ringWidth_.load(std::memory_order_acquire);
    out.height = ringHeight_.load(std::memory_order_acquire);
    return out;
}

bool WinDisplayCaptureHub::allocateSharedRing(uint32_t width, uint32_t height, DXGI_FORMAT format,
                                              std::string& errorDetail) noexcept {
    if (!device_ || width == 0U || height == 0U) return false;
    releaseSharedRing();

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
            releaseSharedRing();
            return false;
        }
        ringTextures_[i].reset(rawTex);

        ComPtr<IDXGIResource1> res1;
        IDXGIResource1* rawRes1 = nullptr;
        hr = rawTex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&rawRes1));
        if (FAILED(hr) || rawRes1 == nullptr) {
            errorDetail = "QueryInterface(IDXGIResource1) failed on shared texture.";
            releaseSharedRing();
            return false;
        }
        res1.reset(rawRes1);

        HANDLE ntHandle = nullptr;
        hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &ntHandle);
        if (FAILED(hr) || ntHandle == nullptr) {
            errorDetail = "IDXGIResource1::CreateSharedHandle failed.";
            releaseSharedRing();
            return false;
        }
        ringTextureHandles_[i].reset(ntHandle);
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
    }

    if (device5_) {
        ID3D11Fence* rawFence = nullptr;
        if (SUCCEEDED(device5_->CreateFence(0ULL, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence),
                                            reinterpret_cast<void**>(&rawFence))) &&
            rawFence != nullptr) {
            sharedFence_.reset(rawFence);
            HANDLE fenceNt = nullptr;
            if (SUCCEEDED(
                    sharedFence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceNt)) &&
                fenceNt != nullptr) {
                sharedFenceHandle_.reset(fenceNt);
            }
        }
    }

    ringWidth_.store(width, std::memory_order_release);
    ringHeight_.store(height, std::memory_order_release);
    ringFormat_.store(static_cast<uint32_t>(format), std::memory_order_release);
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
    return true;
}

void WinDisplayCaptureHub::releaseSharedRing() noexcept {
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        ringTextureHandles_[i].reset();
        ringTextures_[i].reset();
    }
    sharedFenceHandle_.reset();
    sharedFence_.reset();
}

bool WinDisplayCaptureHub::duplicateRingHandles(SharedRingHandles& out) const noexcept {
    out = {};
    const uint64_t gen = generation_.load(std::memory_order_acquire);
    if (gen == 0ULL) return false;
    const HANDLE self = GetCurrentProcess();
    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        if (!ringTextureHandles_[i]) return false;
        if (DuplicateHandle(self, ringTextureHandles_[i].get(), self, &out.textureHandles[i], 0U,
                            FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
            for (size_t j = 0U; j < i; ++j) {
                if (out.textureHandles[j] != nullptr) CloseHandle(out.textureHandles[j]);
                out.textureHandles[j] = nullptr;
            }
            return false;
        }
    }
    if (sharedFenceHandle_) {
        (void)DuplicateHandle(self, sharedFenceHandle_.get(), self, &out.fenceHandle, 0U, FALSE,
                              DUPLICATE_SAME_ACCESS);
    }
    out.generation = gen;
    out.width = ringWidth_.load(std::memory_order_acquire);
    out.height = ringHeight_.load(std::memory_order_acquire);
    out.format = static_cast<DXGI_FORMAT>(ringFormat_.load(std::memory_order_acquire));
    out.adapterLuidLow = info_.adapterLuidLow;
    out.adapterLuidHigh = info_.adapterLuidHigh;
    return true;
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
                                             CapturedFrameSlotMeta& outMetaCopy) noexcept {
    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;
    CapturedFrameSlotMeta& slot = slots_[idx];
    slot.activeReaders.fetch_add(1U, std::memory_order_acq_rel);
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
        if ((s1 & 1ULL) != 0ULL || s1 == 0ULL) continue;
        outMetaCopy.fenceValue = slot.fenceValue;
        outMetaCopy.capturedAtSteadyNs = slot.capturedAtSteadyNs;
        outMetaCopy.width = slot.width;
        outMetaCopy.height = slot.height;
        outMetaCopy.nativeFormat = slot.nativeFormat;
        outMetaCopy.rotation = slot.rotation;
        outMetaCopy.colorSpace = slot.colorSpace;
        outMetaCopy.sdrWhiteNits = slot.sdrWhiteNits;
        outMetaCopy.peakNits = slot.peakNits;
        outMetaCopy.cursorEmbedded = slot.cursorEmbedded;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) == s1) {
            outMetaCopy.seq.store(s1, std::memory_order_relaxed);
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
            if (virtualRing_->width() != ringWidth_.load(std::memory_order_relaxed) ||
                virtualRing_->height() != ringHeight_.load(std::memory_order_relaxed) ||
                static_cast<uint32_t>(virtualRing_->format()) !=
                    ringFormat_.load(std::memory_order_relaxed)) {
                std::string reallocErr;
                if (!allocateSharedRing(virtualRing_->width(), virtualRing_->height(),
                                        virtualRing_->format(), reallocErr)) {
                    break;
                }
            }
            const std::optional<satdisplay::FrameSlot> taken =
                virtualRing_->take(*context_.get(), *ringTextures_[slotIdx].get());
            if (!taken) {
                const HANDLE waits[2] = {stopEvent_.get(), virtualRing_->frameEvent()};
                const DWORD res = WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
                if (res == WAIT_OBJECT_0) break;
                continue;
            }

            const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
            if (context4_ && sharedFence_) {
                (void)context4_->Signal(sharedFence_.get(), nextFence);
            }
            context_->Flush();

            CapturedFrameSlotMeta& meta = slots_[slotIdx];
            const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
            meta.seq.store(nextEven - 1ULL, std::memory_order_release);
            meta.fenceValue = nextFence;
            meta.capturedAtSteadyNs = steadyNowNs();
            meta.width = virtualRing_->width();
            meta.height = virtualRing_->height();
            meta.nativeFormat = static_cast<uint32_t>(virtualRing_->format());
            meta.rotation = DisplayRotation::Identity;
            meta.colorSpace = colorSpaceForRing(virtualRing_->format(), taken->colorSpace);
            meta.sdrWhiteNits = taken->sdrWhiteNits > 0U ? static_cast<float>(taken->sdrWhiteNits)
                                                         : DEFAULT_SDR_WHITE_NITS;
            meta.peakNits =
                taken->peakNits > 0U ? static_cast<float>(taken->peakNits) : DEFAULT_HDR_PEAK_NITS;
            meta.cursorEmbedded = false;
            meta.seq.store(nextEven, std::memory_order_release);
            latestSlot_.store(slotIdx, std::memory_order_release);
            latestSeq_.store(nextEven, std::memory_order_release);
            if (frameEvent_) SetEvent(frameEvent_.get());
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

        if (ICursorSink* const curSink = cursorSink_.load(std::memory_order_acquire)) {
            CursorUpdate cu;
            cu.seq = ++cursorSeq_;
            cu.displayKey = info_.displayKey;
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
        if (acq.width != ringWidth_.load(std::memory_order_relaxed) ||
            acq.height != ringHeight_.load(std::memory_order_relaxed) ||
            static_cast<uint32_t>(srcFmt) != ringFormat_.load(std::memory_order_relaxed)) {
            std::string reallocErr;
            if (!allocateSharedRing(acq.width, acq.height, srcFmt, reallocErr)) continue;
        }

        const uint32_t slotIdx = chooseVictimSlot();
        context_->CopyResource(ringTextures_[slotIdx].get(), acq.gpuTexture);
        const uint64_t nextFence = fenceCounter_.fetch_add(1ULL, std::memory_order_relaxed) + 1;
        if (context4_ && sharedFence_) { (void)context4_->Signal(sharedFence_.get(), nextFence); }
        context_->Flush();

        CapturedFrameSlotMeta& meta = slots_[slotIdx];
        const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
        meta.seq.store(nextEven - 1ULL, std::memory_order_release);
        meta.fenceValue = nextFence;
        meta.capturedAtSteadyNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(acq.capturedAt.time_since_epoch())
                .count());
        meta.width = acq.width;
        meta.height = acq.height;
        meta.nativeFormat = static_cast<uint32_t>(srcFmt);
        meta.rotation = acq.rotation;
        meta.colorSpace = acq.colorSpace;
        meta.sdrWhiteNits = acq.sdrWhiteNits;
        meta.peakNits = acq.peakNits;
        meta.cursorEmbedded = !startSpec_.cursorChannel;
        meta.seq.store(nextEven, std::memory_order_release);
        latestSlot_.store(slotIdx, std::memory_order_release);
        latestSeq_.store(nextEven, std::memory_order_release);
        if (frameEvent_) SetEvent(frameEvent_.get());
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::win

#endif
