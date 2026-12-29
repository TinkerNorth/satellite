// SPDX-License-Identifier: MIT
// Lightweight COM smart pointer compatible with both MSVC WDK and MinGW64
// (where <wrl/client.h> is absent).
#pragma once

#include <unknwn.h>

#include <utility>

namespace satdisplay::frames {

template <typename T> class ComPtr {
  public:
    ComPtr() noexcept = default;
    explicit ComPtr(T* p) noexcept : ptr_(p) {}
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ~ComPtr() { reset(); }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            if (other.ptr_) other.ptr_->AddRef();
            if (ptr_) ptr_->Release();
            ptr_ = other.ptr_;
        }
        return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            if (ptr_) ptr_->Release();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void reset(T* p = nullptr) noexcept {
        if (ptr_) ptr_->Release();
        ptr_ = p;
    }

    T* Get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T** put() noexcept {
        reset();
        return &ptr_;
    }
    void** putVoid() noexcept { return reinterpret_cast<void**>(put()); }

    template <typename U> HRESULT As(ComPtr<U>& out) const noexcept {
        if (!ptr_) return E_POINTER;
        return ptr_->QueryInterface(__uuidof(U), out.putVoid());
    }

  private:
    T* ptr_ = nullptr;
};

} // namespace satdisplay::frames
