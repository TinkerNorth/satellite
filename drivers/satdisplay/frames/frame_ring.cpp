// SPDX-License-Identifier: MIT
#include "frames/frame_ring.h"

#include "core/screen/satdisplay_frame_page.h"

#include <dxgi1_4.h>

#include <new>

namespace satdisplay::frames {

namespace {

constexpr std::size_t GRANTED_HANDLES = FRAME_SLOTS + 2;
constexpr UINT SHARED_BINDS =
    static_cast<UINT>(D3D11_BIND_RENDER_TARGET) | static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE);
constexpr UINT SHARED_MISC = static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_NTHANDLE) |
                             static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
constexpr std::array<D3D_FEATURE_LEVEL, 2> FEATURE_LEVELS{D3D_FEATURE_LEVEL_11_1,
                                                          D3D_FEATURE_LEVEL_11_0};

HRESULT deviceOn(const LUID adapterLuid, ComPtr<ID3D11Device>& device) {
    ComPtr<IDXGIFactory4> factory;
    HRESULT result = CreateDXGIFactory1(__uuidof(IDXGIFactory4), factory.putVoid());
    if (FAILED(result)) { return result; }
    ComPtr<IDXGIAdapter> adapter;
    result = factory->EnumAdapterByLuid(adapterLuid, __uuidof(IDXGIAdapter), adapter.putVoid());
    if (FAILED(result)) { return result; }
    return D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, FEATURE_LEVELS.data(),
                             static_cast<UINT>(FEATURE_LEVELS.size()), D3D11_SDK_VERSION,
                             device.put(), nullptr, nullptr);
}

D3D11_TEXTURE2D_DESC sharedDesc(const RingShape& shape) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = shape.width;
    desc.Height = shape.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = shape.format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = SHARED_BINDS;
    desc.MiscFlags = SHARED_MISC;
    return desc;
}

std::uint64_t handleValue(const HANDLE handle) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
}

class Granted {
  public:
    explicit Granted(const HANDLE process) : process_(process) {}
    ~Granted() {
        if (kept_) { return; }
        for (std::size_t at = 0; at < count_; ++at) {
            DuplicateHandle(process_, put_[at], nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
        }
    }
    Granted(const Granted&) = delete;
    Granted& operator=(const Granted&) = delete;

    bool put(const HANDLE source, const DWORD access, const DWORD options, std::uint64_t& value) {
        HANDLE target = nullptr;
        if (count_ == put_.size() || DuplicateHandle(GetCurrentProcess(), source, process_, &target,
                                                     access, FALSE, options) == FALSE) {
            return false;
        }
        put_[count_++] = target;
        value = handleValue(target);
        return true;
    }

    void keep() { kept_ = true; }

  private:
    HANDLE process_;
    std::array<HANDLE, GRANTED_HANDLES> put_{};
    std::size_t count_{0};
    bool kept_{false};
};

} // namespace

bool sameShape(const RingShape& one, const RingShape& other) {
    return one.adapter.LowPart == other.adapter.LowPart &&
           one.adapter.HighPart == other.adapter.HighPart && one.width == other.width &&
           one.height == other.height && one.format == other.format;
}

std::shared_ptr<FrameRing> FrameRing::make(const RingShape& shape, const std::uint64_t generation) {
    std::shared_ptr<FrameRing> ring;
    try {
        ring.reset(new FrameRing(shape, generation));
    } catch (const std::bad_alloc&) { return nullptr; }
    if (!ring->makeTextures() || !ring->makePage()) { return nullptr; }
    return ring;
}

FrameRing::~FrameRing() {
    if (page_ != nullptr) {
        end(RingEnd::DisplayGone);
        UnmapViewOfFile(page_);
    }
    for (const HANDLE handle : textures_) {
        if (handle != nullptr) { CloseHandle(handle); }
    }
    for (const HANDLE handle : {section_, event_}) {
        if (handle != nullptr) { CloseHandle(handle); }
    }
}

bool FrameRing::makeTextures() {
    if (FAILED(deviceOn(shape_.adapter, device_))) { return false; }
    const D3D11_TEXTURE2D_DESC desc = sharedDesc(shape_);
    for (std::uint32_t slot = 0; slot < FRAME_SLOTS; ++slot) {
        ComPtr<IDXGIResource1> resource;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, owned_[slot].put())) ||
            FAILED(owned_[slot].As(resource)) ||
            FAILED(resource->CreateSharedHandle(
                nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                &textures_[slot]))) {
            return false;
        }
    }
    return true;
}

bool FrameRing::makePage() {
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(FRAME_PAGE_BYTES), nullptr);
    if (event_ == nullptr || section_ == nullptr) { return false; }
    void* const view = MapViewOfFile(section_, FILE_MAP_WRITE, 0, 0, FRAME_PAGE_BYTES);
    if (view == nullptr) { return false; }
    page_ = new (view) FramePage{};
    page_->ringGeneration = generation_;
    page_->width = shape_.width;
    page_->height = shape_.height;
    page_->format = static_cast<std::uint32_t>(shape_.format);
    page_->slotCount = FRAME_SLOTS;
    return true;
}

bool FrameRing::grant(const HANDLE process, FramesReply& reply) const {
    Granted granted(process);
    FramesReply filled = reply;
    for (std::uint32_t slot = 0; slot < FRAME_SLOTS; ++slot) {
        if (!granted.put(textures_[slot], 0, DUPLICATE_SAME_ACCESS, filled.textures[slot])) {
            return false;
        }
    }
    if (!granted.put(section_, FILE_MAP_READ, 0, filled.page) ||
        !granted.put(event_, SYNCHRONIZE, 0, filled.frameEvent)) {
        return false;
    }
    granted.keep();
    filled.ringGeneration = generation_;
    filled.adapter = AdapterLuid{shape_.adapter.LowPart, shape_.adapter.HighPart};
    filled.width = shape_.width;
    filled.height = shape_.height;
    filled.format = static_cast<std::uint32_t>(shape_.format);
    filled.slotCount = FRAME_SLOTS;
    reply = filled;
    return true;
}

void FrameRing::signal() const { SetEvent(event_); }

void FrameRing::end(const RingEnd why) const {
    if (endPage(*page_, why)) { signal(); }
}

bool FrameRing::live() const { return loadEnd(*page_) == std::optional<RingEnd>(RingEnd::Live); }

} // namespace satdisplay::frames
