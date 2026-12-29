// SPDX-License-Identifier: LGPL-3.0-or-later

// Minimal COM and Win32 RAII helpers shared across the Windows screen pipeline.
// Avoids WRL so both MSVC and MSYS2 MinGW-w64 compile identically.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/checked_io.h"
#include "platform/windows/win_utf8.h"

#include <cstdio>
#include <string>
#include <string_view>

namespace satellite::screen::win {

template <class T> class ComPtr {
  public:
    ComPtr() noexcept = default;
    explicit ComPtr(T* ptr) noexcept : ptr_(ptr) {}
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_ != nullptr) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ~ComPtr() { reset(); }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this == &other) return *this;
        reset();
        ptr_ = other.ptr_;
        if (ptr_ != nullptr) ptr_->AddRef();
        return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this == &other) return *this;
        reset();
        ptr_ = other.ptr_;
        other.ptr_ = nullptr;
        return *this;
    }

    void reset(T* ptr = nullptr) noexcept {
        if (ptr_ != nullptr) ptr_->Release();
        ptr_ = ptr;
    }

    T* get() const noexcept { return ptr_; }
    T** put() noexcept {
        reset();
        return &ptr_;
    }
    void** vput() noexcept {
        reset();
        return reinterpret_cast<void**>(&ptr_);
    }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

  private:
    T* ptr_ = nullptr;
};

class UniqueHandle {
  public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~UniqueHandle() { reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this == &other) return *this;
        reset();
        handle_ = other.handle_;
        other.handle_ = nullptr;
        return *this;
    }

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = handle;
    }
    HANDLE get() const noexcept { return handle_; }
    explicit operator bool() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

  private:
    HANDLE handle_ = nullptr;
};

inline std::string hrHex(HRESULT hr) {
    char buf[16]{};
    const int written = std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return satellite::io::formatted(written, buf) ? std::string(buf) : std::string();
}

inline std::string wideToUtf8(std::wstring_view wide) { return satellite::win::wideToUtf8(wide); }

inline std::wstring utf8ToWide(std::string_view utf8) { return satellite::win::utf8ToWide(utf8); }

} // namespace satellite::screen::win

#endif
