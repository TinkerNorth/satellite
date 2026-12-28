// SPDX-License-Identifier: MIT
#include "driver/swapchain.h"

#include "driver/trace.h"

#include <avrt.h>

#include <algorithm>
#include <array>
#include <new>
#include <system_error>
#include <utility>

namespace satdisplay::driver {

namespace {

constexpr DWORD FRAME_WAIT_MS = 1'000;
constexpr wchar_t MMCSS_TASK[] = L"DisplayPostProcessing";
constexpr std::array<D3D_FEATURE_LEVEL, 4> FEATURE_LEVELS{
    D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};

HRESULT createDevice(IDXGIAdapter* adapter, const D3D_DRIVER_TYPE type,
                     Microsoft::WRL::ComPtr<ID3D11Device>& device,
                     Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context) {
    return D3D11CreateDevice(adapter, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             FEATURE_LEVELS.data(), static_cast<UINT>(FEATURE_LEVELS.size()),
                             D3D11_SDK_VERSION, &device, nullptr, &context);
}

HRESULT createDeviceOn(const LUID luid, Microsoft::WRL::ComPtr<ID3D11Device>& device,
                       Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context) {
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    HRESULT result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result)) { return result; }
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    result = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    if (FAILED(result)) { return result; }
    return createDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, device, context);
}

std::uint64_t performanceCounterNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}

class MmcssTask {
  public:
    MmcssTask() : handle_(AvSetMmThreadCharacteristicsW(MMCSS_TASK, &index_)) {}
    ~MmcssTask() {
        if (handle_ != nullptr) { AvRevertMmThreadCharacteristics(handle_); }
    }
    MmcssTask(const MmcssTask&) = delete;
    MmcssTask& operator=(const MmcssTask&) = delete;

  private:
    DWORD index_{};
    HANDLE handle_;
};

} // namespace

SwapchainWorker::SwapchainWorker(const IDDCX_SWAPCHAIN swapchain, const HANDLE frameReady,
                                 const LUID renderAdapter,
                                 std::shared_ptr<frames::RingMailbox> mailbox)
    : swapchain_(swapchain), frameReady_(frameReady),
      stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      committed_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), renderAdapter_(renderAdapter),
      mailbox_(std::move(mailbox)) {}

SwapchainWorker::~SwapchainWorker() {
    if (stop_ != nullptr) { CloseHandle(stop_); }
    if (committed_ != nullptr) { CloseHandle(committed_); }
}

SwapchainWorker* SwapchainWorker::start(const IDDCX_SWAPCHAIN swapchain, const HANDLE frameReady,
                                        const LUID renderAdapter,
                                        std::shared_ptr<frames::RingMailbox> mailbox) {
    auto* worker = new (std::nothrow)
        SwapchainWorker(swapchain, frameReady, renderAdapter, std::move(mailbox));
    if (worker == nullptr) { return nullptr; }
    if (worker->stop_ == nullptr || worker->committed_ == nullptr) {
        delete worker;
        return nullptr;
    }
    WdfObjectReference(reinterpret_cast<WDFOBJECT>(swapchain));
    try {
        worker->thread_ = std::thread(&SwapchainWorker::run, worker);
    } catch (const std::system_error&) {
        WdfObjectDereference(reinterpret_cast<WDFOBJECT>(swapchain));
        delete worker;
        return nullptr;
    }
    return worker;
}

void SwapchainWorker::commit(const bool owned) {
    owned_.store(owned, std::memory_order_release);
    SetEvent(committed_);
}

bool SwapchainWorker::stopWithin(const DWORD timeoutMs) {
    stopping_.store(true, std::memory_order_release);
    SetEvent(stop_);
    return WaitForSingleObject(thread_.native_handle(), timeoutMs) == WAIT_OBJECT_0;
}

void SwapchainWorker::release(SwapchainWorker* const worker) {
    worker->thread_.join();
    delete worker;
}

void SwapchainWorker::abandon(SwapchainWorker* const worker) {
    worker->stopping_.store(true, std::memory_order_release);
    SetEvent(worker->stop_);
    worker->owned_.store(false, std::memory_order_release);
    worker->thread_.detach();
    TraceLoggingWrite(g_trace, "SwapchainWorkerAbandoned");
    if (worker->state_.exchange(State::Abandoned, std::memory_order_acq_rel) == State::Finished) {
        delete worker;
    }
}

bool SwapchainWorker::makeDevice() {
    HRESULT result = createDeviceOn(renderAdapter_, device_, context_);
    onGpu_ = SUCCEEDED(result);
    if (FAILED(result)) {
        TraceLoggingWrite(g_trace, "RenderDeviceOnAdapterFailed", TraceLoggingHResult(result));
        result = createDevice(nullptr, D3D_DRIVER_TYPE_WARP, device_, context_);
    }
    return SUCCEEDED(result) && SUCCEEDED(device_.As(&dxgiDevice_));
}

LUID SwapchainWorker::deviceAdapter() const {
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(dxgiDevice_->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))) {
        return renderAdapter_;
    }
    return desc.AdapterLuid;
}

void SwapchainWorker::publishSurface(frames::RingPublisher& publisher, IDXGIResource* const surface,
                                     const frames::FrameTimes& times) {
    if (surface == nullptr) { return; }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(surface->QueryInterface(IID_PPV_ARGS(&texture)))) { return; }
    publisher.frame(*device_.Get(), *context_.Get(), *texture.Get(), times);
}

bool SwapchainWorker::waitForCommit() {
    const std::array<HANDLE, 2> waits{committed_, stop_};
    const DWORD woke =
        WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, INFINITE);
    return woke == WAIT_OBJECT_0 && owned_.load(std::memory_order_acquire);
}

bool SwapchainWorker::takeFrames(frames::RingPublisher& publisher) {
    const bool hasAcquire2 = IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2);
    for (;;) {
        IDXGIResource* surface = nullptr;
        frames::FrameTimes times{};
        HRESULT acquired = E_FAIL;

        if (hasAcquire2) {
            IDARG_IN_RELEASEANDACQUIREBUFFER2 inArgs{};
            inArgs.Size = sizeof(inArgs);
            inArgs.AcquireSystemMemoryBuffer = FALSE;
            IDARG_OUT_RELEASEANDACQUIREBUFFER2 outArgs{};
            outArgs.MetaData.Size = sizeof(outArgs.MetaData);
            acquired = IddCxSwapChainReleaseAndAcquireBuffer2(swapchain_, &inArgs, &outArgs);
            if (SUCCEEDED(acquired)) {
                surface = outArgs.MetaData.pSurface;
                times.acquiredQpc = performanceCounterNow();
                times.presentQpc = outArgs.MetaData.PresentDisplayQPCTime;
                times.frameNumber = outArgs.MetaData.PresentationFrameNumber;
                times.colorSpace = static_cast<std::uint32_t>(outArgs.MetaData.SurfaceColorSpace);
                times.sdrWhiteNits = static_cast<std::uint16_t>(
                    std::min<UINT>(outArgs.MetaData.SdrWhiteLevel, 10000U));
                if ((outArgs.MetaData.ValidFlags & IDDCX_METADATA2_VALID_FLAGS_HDR10METADATA) !=
                        0U &&
                    outArgs.MetaData.Hdr10FrameMetaData.Type ==
                        IDDCX_HDR10_FRAME_METADATA_TYPE_NEW) {
                    times.peakNits =
                        outArgs.MetaData.Hdr10FrameMetaData.NewMetaData.MaxMasteringLuminance;
                }
            }
        } else {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer{};
            acquired = IddCxSwapChainReleaseAndAcquireBuffer(swapchain_, &buffer);
            if (SUCCEEDED(acquired)) {
                surface = buffer.MetaData.pSurface;
                times.acquiredQpc = performanceCounterNow();
                times.presentQpc = buffer.MetaData.PresentDisplayQPCTime;
                times.frameNumber = buffer.MetaData.PresentationFrameNumber;
                times.colorSpace = static_cast<std::uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                times.sdrWhiteNits = 80;
            }
        }

        if (acquired == E_PENDING) { return true; }
        if (FAILED(acquired)) {
            TraceLoggingWrite(g_trace, "SwapchainAcquireFailed", TraceLoggingHResult(acquired));
            return false;
        }
        if (surface != nullptr) {
            publishSurface(publisher, surface, times);
            surface->Release();
        }
        const HRESULT finished = IddCxSwapChainFinishedProcessingFrame(swapchain_);
        if (FAILED(finished)) {
            TraceLoggingWrite(g_trace, "SwapchainFinishFailed", TraceLoggingHResult(finished));
            return false;
        }
        if (stopping_.load(std::memory_order_acquire)) { return true; }
    }
}

void SwapchainWorker::drain(frames::RingPublisher& publisher) {
    const std::array<HANDLE, 2> waits{frameReady_, stop_};
    for (;;) {
        const DWORD woke = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(),
                                                  FALSE, FRAME_WAIT_MS);
        if (woke == WAIT_TIMEOUT) { continue; }
        if (woke != WAIT_OBJECT_0 || !takeFrames(publisher)) { return; }
    }
}

void SwapchainWorker::run() {
    const MmcssTask task;
    if (makeDevice() && waitForCommit()) {
        IDARG_IN_SWAPCHAINSETDEVICE device{};
        device.pDevice = dxgiDevice_.Get();
        const HRESULT set = IddCxSwapChainSetDevice(swapchain_, &device);
        if (SUCCEEDED(set)) {
            frames::RingPublisher publisher(mailbox_, deviceAdapter(), onGpu_);
            drain(publisher);
        } else {
            TraceLoggingWrite(g_trace, "SwapchainSetDeviceFailed", TraceLoggingHResult(set));
        }
    }
    finish();
}

void SwapchainWorker::finish() {
    dxgiDevice_.Reset();
    context_.Reset();
    device_.Reset();
    if (owned_.load(std::memory_order_acquire)) {
        WdfObjectDelete(reinterpret_cast<WDFOBJECT>(swapchain_));
    }
    WdfObjectDereference(reinterpret_cast<WDFOBJECT>(swapchain_));
    if (state_.exchange(State::Finished, std::memory_order_acq_rel) == State::Abandoned) {
        delete this;
    }
}

} // namespace satdisplay::driver
