// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardened DLL loader for the Windows screen pipeline. Loads system and GPU runtime
// libraries strictly by full path from System32 or a validated DriverStore registration,
// preserving hardenDllSearchPath() and never searching CWD or PATH.
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/win_com.h"

#include <string>
#include <string_view>

namespace satellite::screen::win {

class UniqueModule {
  public:
    UniqueModule() noexcept = default;
    explicit UniqueModule(HMODULE module) noexcept : module_(module) {}
    ~UniqueModule() { reset(); }
    UniqueModule(const UniqueModule&) = delete;
    UniqueModule& operator=(const UniqueModule&) = delete;
    UniqueModule(UniqueModule&& other) noexcept : module_(other.module_) {
        other.module_ = nullptr;
    }
    UniqueModule& operator=(UniqueModule&& other) noexcept {
        if (this == &other) return *this;
        reset();
        module_ = other.module_;
        other.module_ = nullptr;
        return *this;
    }

    void reset(HMODULE module = nullptr) noexcept {
        if (module_ != nullptr) FreeLibrary(module_);
        module_ = module;
    }
    HMODULE get() const noexcept { return module_; }
    explicit operator bool() const noexcept { return module_ != nullptr; }

  private:
    HMODULE module_ = nullptr;
};

// Loads `<System32>\<dllName>` with LOAD_LIBRARY_SEARCH_SYSTEM32. Rejects names with
// path separators.
UniqueModule loadSystem32Dll(std::wstring_view dllName);

// Pins a System32 DLL already loaded in this process (e.g. transitive WARP or
// WinRT dependencies) so its module image cannot be unmapped beneath OS worker
// threads during teardown. No-op if the DLL is not currently loaded.
void pinLoadedSystemDll(const wchar_t* dllName) noexcept;

// Holds one process-lifetime COM multi-threaded apartment (MTA) reference via
// CoIncrementMTAUsage so worker-thread CoUninitialize / RoUninitialize calls
// never drop the process MTA refcount from 1 to 0 and unload in-proc COM,
// WinRT, WASAPI, or Media Foundation servers beneath exiting OS workers.
void pinWindowsComMta() noexcept;

// Holds one process-lifetime Media Foundation (RTWorkQ) reference via a single
// MFStartup call so individual encoder probe/shutdown MFShutdown() calls keep
// the process-wide RTWorkQ refcount >= 1 and never unload mfcore / msmpeg2venc
// mid-process beneath exiting async MFT threads.
void pinWindowsMediaFoundation(HRESULT(WINAPI* mfStartup)(ULONG, DWORD), ULONG version,
                               DWORD flags) noexcept;

// Loads an Intel DriverStore or System32 runtime DLL after verifying its parent directory
// against `isTrustedIntelDriverDir`, using LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
// LOAD_LIBRARY_SEARCH_SYSTEM32 so sibling driver binaries resolve without loosening the
// process search path.
UniqueModule loadVerifiedDriverDll(const std::wstring& fullPath);

// Returns `%SystemRoot%` (e.g. `C:\Windows`) in UTF-8.
std::string windowsRootDirUtf8();

// `-Wcast-function-type`-clean GetProcAddress wrapper matching app_lifecycle.cpp.
template <typename Fn> Fn procAddress(HMODULE module, const char* symbol) noexcept {
    if (module == nullptr || symbol == nullptr) return nullptr;
    using Anything = void (*)();
    return reinterpret_cast<Fn>(reinterpret_cast<Anything>(GetProcAddress(module, symbol)));
}

} // namespace satellite::screen::win

#endif
