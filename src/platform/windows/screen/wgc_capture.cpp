// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/wgc_capture.h"

#include <dxgi.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

#include <atomic>

namespace satellite::screen::win {

// Standard WinRT / Windows.Graphics.Capture ABI definitions matching the Windows 10/11 SDK.
// Declared at external namespace linkage (never in an anonymous namespace): their concrete
// implementations live inside OS DLLs (windows.graphics.capture.dll), so internal linkage
// would let GCC -fdevirtualize treat them as closed-world with zero subclasses and fold
// virtual calls into __cxa_pure_virtual.
struct SizeInt32Abi {
    INT32 Width = 0;
    INT32 Height = 0;
};

struct IClosableAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct IGraphicsCaptureItemInteropAbi : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID riid, void** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID riid,
                                                       void** result) = 0;
};

struct IDirect3D11CaptureFrameAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Surface(IInspectable** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(INT64* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ContentSize(SizeInt32Abi* value) = 0;
};

struct IGraphicsCaptureSessionAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct IGraphicsCaptureSession2Abi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(boolean value) = 0;
};

struct IGraphicsCaptureSession3Abi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(boolean value) = 0;
};

struct IDirect3D11CaptureFramePoolAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Recreate(IInspectable* device, INT32 pixelFormat,
                                               INT32 numberOfBuffers, SizeInt32Abi size) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IDirect3D11CaptureFrameAbi** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(IUnknown* handler, INT64* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(INT64 token) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(IInspectable* item,
                                                           IGraphicsCaptureSessionAbi** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IInspectable** value) = 0;
};

struct IDirect3D11CaptureFramePoolStatics2Abi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE
    CreateFreeThreaded(IInspectable* device, INT32 pixelFormat, INT32 numberOfBuffers,
                       SizeInt32Abi size, IDirect3D11CaptureFramePoolAbi** result) = 0;
};

struct IDirect3DDxgiInterfaceAccessAbi : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** object) = 0;
};

namespace {

constexpr INT32 DIRECTX_PIXEL_FORMAT_B8G8R8A8_UNORM = 87;

constexpr IID IID_IClosableAbi = {
    0x30D5A829, 0x7FA4, 0x4026, {0x83, 0xBB, 0xD7, 0x5B, 0xAE, 0x4E, 0xA9, 0x9E}};
constexpr IID IID_IDirect3DDeviceAbi = {
    0xA37624AB, 0x8D5F, 0x4650, {0x9D, 0x3E, 0x9E, 0xAE, 0x3D, 0x9B, 0xC6, 0x70}};
constexpr IID IID_IGraphicsCaptureItemInteropAbi = {
    0x3628E81B, 0x3CAC, 0x4C60, {0xB7, 0xF4, 0x23, 0xCE, 0x0E, 0x0C, 0x33, 0x56}};
constexpr IID IID_IGraphicsCaptureItemAbi = {
    0x79C3F95B, 0x31F7, 0x4EC2, {0xA4, 0x64, 0x63, 0x2E, 0xF5, 0xD3, 0x07, 0x60}};
constexpr IID IID_IDirect3D11CaptureFramePoolStatics2Abi = {
    0x589B103F, 0x6BBC, 0x5DF5, {0xA9, 0x91, 0x02, 0xE2, 0x8B, 0x3B, 0x66, 0xD5}};
constexpr IID IID_IDirect3D11CaptureFramePoolAbi = {
    0x24EB6D22, 0x1975, 0x422E, {0x82, 0xE7, 0x78, 0x0D, 0xBD, 0x8D, 0xDF, 0x24}};
constexpr IID IID_IGraphicsCaptureSession2Abi = {
    0x2C39AE40, 0x7D2E, 0x5044, {0x80, 0x4E, 0x8B, 0x67, 0x99, 0xD4, 0xCF, 0x9E}};
constexpr IID IID_IGraphicsCaptureSession3Abi = {
    0xF2CDD966, 0x22AE, 0x5EA1, {0x95, 0x96, 0x3A, 0x28, 0x93, 0x44, 0xC3, 0xBE}};
constexpr IID IID_IDirect3DDxgiInterfaceAccessAbi = {
    0xA9B3D012, 0x3DF2, 0x4EE3, {0xB8, 0xD1, 0x86, 0x95, 0xF4, 0x57, 0xD3, 0xC1}};
// Parameterized WinRT IID for ITypedEventHandler<Direct3D11CaptureFramePool*, IInspectable*>.
constexpr IID IID_WgcFrameArrivedHandlerAbi = {
    0x51A947F7, 0x79CF, 0x5A3E, {0xA3, 0xA5, 0x12, 0x89, 0xCF, 0xA6, 0xDF, 0xE8}};
constexpr IID IID_IAgileObjectAbi = {
    0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

struct IWgcFrameArrivedHandlerAbi : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IDirect3D11CaptureFramePoolAbi* sender,
                                             IInspectable* args) = 0;
};

struct WgcFrameArrivedHandler final : IWgcFrameArrivedHandlerAbi {
    explicit WgcFrameArrivedHandler(HANDLE wakeEvent) noexcept : wakeEvent_(wakeEvent) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_WgcFrameArrivedHandlerAbi) ||
            IsEqualIID(riid, IID_IAgileObjectAbi)) {
            *ppv = static_cast<IWgcFrameArrivedHandlerAbi*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1UL, std::memory_order_relaxed) + 1UL;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1UL, std::memory_order_acq_rel) - 1UL;
        if (next == 0UL) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IDirect3D11CaptureFramePoolAbi* /*sender*/,
                                     IInspectable* /*args*/) override {
        const HANDLE ev = wakeEvent_.load(std::memory_order_acquire);
        if (ev != nullptr) SetEvent(ev);
        return S_OK;
    }

    void detachEvent() noexcept { wakeEvent_.store(nullptr, std::memory_order_release); }

  private:
    std::atomic<ULONG> refCount_{1UL};
    std::atomic<HANDLE> wakeEvent_{nullptr};
};

using CreateDirect3D11DeviceFromDXGIDeviceFn = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);

class ScopedHString {
  public:
    explicit ScopedHString(const wchar_t* text) noexcept {
        if (text != nullptr) {
            WindowsCreateString(text, static_cast<UINT32>(wcslen(text)), &value_);
        }
    }
    ~ScopedHString() {
        if (value_ != nullptr) WindowsDeleteString(value_);
    }
    ScopedHString(const ScopedHString&) = delete;
    ScopedHString& operator=(const ScopedHString&) = delete;
    HSTRING get() const noexcept { return value_; }

  private:
    HSTRING value_ = nullptr;
};

void closeIfClosable(IUnknown* obj) noexcept {
    if (obj == nullptr) return;
    ComPtr<IClosableAbi> closable;
    if (SUCCEEDED(obj->QueryInterface(IID_IClosableAbi, closable.vput())) && closable) {
        closable->Close();
    }
}

} // namespace

bool WgcCapture::initialize(ID3D11Device* device, ID3D11DeviceContext* context, HMONITOR monitor,
                            uint32_t width, uint32_t height, std::string& errorDetail,
                            int64_t& errorCode) {
    shutdown();
    if (device == nullptr || context == nullptr || monitor == nullptr || width == 0U ||
        height == 0U) {
        errorDetail = "invalid WGC capture arguments";
        errorCode = static_cast<int64_t>(E_INVALIDARG);
        return false;
    }

    // Declared first so on any early error return, every local ComPtr and
    // ScopedHString destructs strictly BEFORE shutdown() calls RoUninitialize()
    // or releases d3d11Mod_.
    struct RollbackGuard {
        WgcCapture* self = nullptr;
        ~RollbackGuard() {
            if (self != nullptr) self->shutdown();
        }
        void dismiss() noexcept { self = nullptr; }
    } rollback{this};

    pinWindowsComMta();
    const HRESULT roHr = RoInitialize(RO_INIT_MULTITHREADED);
    if (SUCCEEDED(roHr)) {
        roInitialized_ = true;
    } else if (roHr != RPC_E_CHANGED_MODE) {
        errorDetail = "RoInitialize failed (" + hrHex(roHr) + ")";
        errorCode = static_cast<int64_t>(roHr);
        return false;
    }
    pinLoadedSystemDll(L"combase.dll");

    d3d11Mod_ = loadSystem32Dll(L"d3d11.dll");
    if (!d3d11Mod_) {
        errorDetail = "d3d11.dll could not be loaded from System32";
        errorCode = static_cast<int64_t>(GetLastError());
        return false;
    }
    const auto createWinrtDevice = procAddress<CreateDirect3D11DeviceFromDXGIDeviceFn>(
        d3d11Mod_.get(), "CreateDirect3D11DeviceFromDXGIDevice");
    if (createWinrtDevice == nullptr) {
        errorDetail = "CreateDirect3D11DeviceFromDXGIDevice unavailable on this Windows version";
        errorCode = ERROR_PROC_NOT_FOUND;
        return false;
    }

    device->AddRef();
    device_.reset(device);
    context->AddRef();
    context_.reset(context);

    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = device_->QueryInterface(__uuidof(IDXGIDevice), dxgiDevice.vput());
    if (FAILED(hr) || !dxgiDevice) {
        errorDetail = "IDXGIDevice query failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    ComPtr<IInspectable> d3dWinrtInspectable;
    hr = createWinrtDevice(dxgiDevice.get(), d3dWinrtInspectable.put());
    if (FAILED(hr) || !d3dWinrtInspectable) {
        errorDetail = "CreateDirect3D11DeviceFromDXGIDevice failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    ComPtr<IInspectable> d3dWinrtDevice;
    hr = d3dWinrtInspectable->QueryInterface(IID_IDirect3DDeviceAbi, d3dWinrtDevice.vput());
    if (FAILED(hr) || !d3dWinrtDevice) {
        errorDetail = "IDirect3DDevice query failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    winrtDevice_.reset(d3dWinrtDevice.get());
    winrtDevice_->AddRef();

    ScopedHString itemClass(L"Windows.Graphics.Capture.GraphicsCaptureItem");
    ComPtr<IGraphicsCaptureItemInteropAbi> itemInterop;
    hr = RoGetActivationFactory(itemClass.get(), IID_IGraphicsCaptureItemInteropAbi,
                                itemInterop.vput());
    pinLoadedSystemDll(L"windows.graphics.capture.dll");
    pinLoadedSystemDll(L"d3d10warp.dll");
    if (FAILED(hr) || !itemInterop) {
        errorDetail = "IGraphicsCaptureItemInterop unavailable (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    ComPtr<IInspectable> item;
    hr = itemInterop->CreateForMonitor(monitor, IID_IGraphicsCaptureItemAbi, item.vput());
    if (FAILED(hr) || !item) {
        errorDetail = "CreateForMonitor failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    captureItem_.reset(item.get());
    captureItem_->AddRef();

    ScopedHString poolClass(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
    ComPtr<IDirect3D11CaptureFramePoolStatics2Abi> poolStatics;
    hr = RoGetActivationFactory(poolClass.get(), IID_IDirect3D11CaptureFramePoolStatics2Abi,
                                poolStatics.vput());
    if (FAILED(hr) || !poolStatics) {
        errorDetail = "Direct3D11CaptureFramePoolStatics2 unavailable (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    ComPtr<IDirect3D11CaptureFramePoolAbi> pool;
    const SizeInt32Abi size{static_cast<INT32>(width), static_cast<INT32>(height)};
    hr = poolStatics->CreateFreeThreaded(d3dWinrtDevice.get(), DIRECTX_PIXEL_FORMAT_B8G8R8A8_UNORM,
                                         2, size, pool.put());
    if (FAILED(hr) || !pool) {
        errorDetail = "CreateFreeThreaded failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    framePool_.reset(pool.get());
    framePool_->AddRef();
    poolWidth_ = width;
    poolHeight_ = height;

    if (frameArrivedEvent_ != nullptr) {
        auto* handler = new WgcFrameArrivedHandler(frameArrivedEvent_);
        INT64 token = 0;
        if (SUCCEEDED(pool->add_FrameArrived(handler, &token))) {
            frameArrivedHandler_.reset(handler);
            frameArrivedToken_ = token;
            frameArrivedRegistered_ = true;
        } else {
            handler->Release();
        }
    }

    ComPtr<IGraphicsCaptureSessionAbi> sess;
    hr = pool->CreateCaptureSession(item.get(), sess.put());
    if (FAILED(hr) || !sess) {
        errorDetail = "CreateCaptureSession failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    session_.reset(sess.get());
    session_->AddRef();

    // Best-effort optional Win10 2004 / Win11 21H2 controls: enable cursor, hide yellow border.
    ComPtr<IGraphicsCaptureSession2Abi> sess2;
    if (SUCCEEDED(sess->QueryInterface(IID_IGraphicsCaptureSession2Abi, sess2.vput())) && sess2) {
        sess2->put_IsCursorCaptureEnabled(1);
    }
    ComPtr<IGraphicsCaptureSession3Abi> sess3;
    if (SUCCEEDED(sess->QueryInterface(IID_IGraphicsCaptureSession3Abi, sess3.vput())) && sess3) {
        sess3->put_IsBorderRequired(0);
    }

    hr = sess->StartCapture();
    if (FAILED(hr)) {
        errorDetail = "StartCapture failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    rollback.dismiss();
    return true;
}

bool WgcCapture::ensureGpuCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc) {
    if (gpuCopyTex_ && gpuCopyDesc_.Width == srcDesc.Width &&
        gpuCopyDesc_.Height == srcDesc.Height && gpuCopyDesc_.Format == srcDesc.Format) {
        return true;
    }
    gpuCopyTex_.reset();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = srcDesc.Width;
    desc.Height = srcDesc.Height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = srcDesc.Format;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, gpuCopyTex_.put())) || !gpuCopyTex_) {
        return false;
    }
    gpuCopyDesc_ = desc;
    return true;
}

WgcAcquiredFrame WgcCapture::acquire() {
    WgcAcquiredFrame out;
    if (!framePool_ || !device_ || !context_) {
        out.fatal = true;
        return out;
    }

    ComPtr<IDirect3D11CaptureFramePoolAbi> pool;
    const HRESULT qhr = framePool_->QueryInterface(IID_IDirect3D11CaptureFramePoolAbi, pool.vput());
    if (FAILED(qhr) || !pool) {
        out.fatal = true;
        out.errorCode = static_cast<int64_t>(qhr);
        return out;
    }

    // Drain to the newest available frame so latency never builds in the 2-frame pool.
    ComPtr<IDirect3D11CaptureFrameAbi> newest;
    while (true) {
        ComPtr<IDirect3D11CaptureFrameAbi> next;
        const HRESULT hr = pool->TryGetNextFrame(next.put());
        if (FAILED(hr)) {
            out.fatal = true;
            out.errorCode = static_cast<int64_t>(hr);
            if (newest) closeIfClosable(newest.get());
            return out;
        }
        if (!next) break;
        if (newest) closeIfClosable(newest.get());
        newest = std::move(next);
    }
    if (!newest) return out;

    // Recreate the 2-buffer pool when monitor resolution or rotation changes so
    // captured frames are never clipped or black-padded.
    SizeInt32Abi contentSize{};
    if (SUCCEEDED(newest->get_ContentSize(&contentSize)) && contentSize.Width > 0 &&
        contentSize.Height > 0 &&
        (static_cast<uint32_t>(contentSize.Width) != poolWidth_ ||
         static_cast<uint32_t>(contentSize.Height) != poolHeight_)) {
        closeIfClosable(newest.get());
        newest.reset();
        ComPtr<IInspectable> d3dDevice;
        if (winrtDevice_ &&
            SUCCEEDED(winrtDevice_->QueryInterface(IID_IDirect3DDeviceAbi, d3dDevice.vput())) &&
            d3dDevice) {
            const HRESULT rhr = pool->Recreate(d3dDevice.get(), DIRECTX_PIXEL_FORMAT_B8G8R8A8_UNORM,
                                               2, contentSize);
            if (SUCCEEDED(rhr)) {
                poolWidth_ = static_cast<uint32_t>(contentSize.Width);
                poolHeight_ = static_cast<uint32_t>(contentSize.Height);
            } else {
                out.fatal = true;
                out.errorCode = static_cast<int64_t>(rhr);
            }
        }
        return out;
    }

    const auto now = std::chrono::steady_clock::now();
    ComPtr<IInspectable> surface;
    if (SUCCEEDED(newest->get_Surface(surface.put())) && surface) {
        ComPtr<IDirect3DDxgiInterfaceAccessAbi> access;
        if (SUCCEEDED(
                surface->QueryInterface(IID_IDirect3DDxgiInterfaceAccessAbi, access.vput())) &&
            access) {
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D), srcTex.vput())) &&
                srcTex) {
                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTex->GetDesc(&srcDesc);
                if (ensureGpuCopyTexture(srcDesc)) {
                    context_->CopyResource(gpuCopyTex_.get(), srcTex.get());
                    out.hasFrame = true;
                    out.capturedAt = now;
                    out.gpuTexture = gpuCopyTex_.get();
                    out.width = gpuCopyDesc_.Width;
                    out.height = gpuCopyDesc_.Height;
                }
            }
        }
    }
    closeIfClosable(newest.get());
    return out;
}

void WgcCapture::shutdown() noexcept {
    if (frameArrivedRegistered_ && framePool_) {
        ComPtr<IDirect3D11CaptureFramePoolAbi> pool;
        if (SUCCEEDED(
                framePool_->QueryInterface(IID_IDirect3D11CaptureFramePoolAbi, pool.vput())) &&
            pool) {
            pool->remove_FrameArrived(frameArrivedToken_);
        }
        frameArrivedRegistered_ = false;
        frameArrivedToken_ = 0;
    }
    if (frameArrivedHandler_) {
        static_cast<WgcFrameArrivedHandler*>(frameArrivedHandler_.get())->detachEvent();
        frameArrivedHandler_.reset();
    }
    if (session_) closeIfClosable(session_.get());
    if (framePool_) closeIfClosable(framePool_.get());
    session_.reset();
    framePool_.reset();
    captureItem_.reset();
    winrtDevice_.reset();
    gpuCopyTex_.reset();
    gpuCopyDesc_ = {};
    poolWidth_ = 0;
    poolHeight_ = 0;
    context_.reset();
    device_.reset();
    d3d11Mod_.reset();
    if (roInitialized_) {
        RoUninitialize();
        roInitialized_ = false;
    }
}

} // namespace satellite::screen::win

#endif
