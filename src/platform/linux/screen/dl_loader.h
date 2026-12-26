// SPDX-License-Identifier: LGPL-3.0-or-later

// Lightweight RAII dlopen/dlsym wrapper used by every Linux media, GPU,
// display, audio, and D-Bus adapter so Satellite ships one Linux binary with
// zero hard link-time dependencies on desktop or media libraries.
#pragma once

#include <dlfcn.h>

#include <span>
#include <string>
#include <utility>

namespace satellite::screen::linuxos {

class DynamicLibrary {
  public:
    DynamicLibrary() = default;
    ~DynamicLibrary() { close(); }
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;

    DynamicLibrary(DynamicLibrary&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)),
          loadedName_(std::move(other.loadedName_)) {}

    DynamicLibrary& operator=(DynamicLibrary&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = std::exchange(other.handle_, nullptr);
            loadedName_ = std::move(other.loadedName_);
        }
        return *this;
    }

    bool open(const char* soname, bool noDelete = false) noexcept {
        close();
        if (soname == nullptr || soname[0] == '\0') return false;
        unsigned int flags =
            static_cast<unsigned int>(RTLD_LAZY) | static_cast<unsigned int>(RTLD_LOCAL);
#ifdef RTLD_NODELETE
        if (noDelete) flags |= static_cast<unsigned int>(RTLD_NODELETE);
#else
        static_cast<void>(noDelete);
#endif
        handle_ = ::dlopen(soname, static_cast<int>(flags));
        if (handle_ != nullptr) {
            loadedName_ = soname;
            return true;
        }
        return false;
    }

    bool openFirst(std::span<const char* const> candidates, bool noDelete = false) noexcept {
        for (const char* name : candidates) {
            if (open(name, noDelete)) return true;
        }
        return false;
    }

    void close() noexcept {
        if (handle_ != nullptr) {
            ::dlclose(handle_);
            handle_ = nullptr;
        }
        loadedName_.clear();
    }

    bool isOpen() const noexcept { return handle_ != nullptr; }
    const std::string& loadedName() const noexcept { return loadedName_; }

    template <typename Fn> bool load(const char* symbol, Fn& out) const noexcept {
        out = nullptr;
        if (handle_ == nullptr || symbol == nullptr) return false;
        void* const raw = ::dlsym(handle_, symbol);
        if (raw == nullptr) return false;
        out = reinterpret_cast<Fn>(raw);
        return true;
    }

    template <typename Fn> Fn loadOptional(const char* symbol) const noexcept {
        Fn fn = nullptr;
        if (handle_ == nullptr || symbol == nullptr) return nullptr;
        void* const raw = ::dlsym(handle_, symbol);
        if (raw != nullptr) fn = reinterpret_cast<Fn>(raw);
        return fn;
    }

  private:
    void* handle_ = nullptr;
    std::string loadedName_;
};

} // namespace satellite::screen::linuxos
