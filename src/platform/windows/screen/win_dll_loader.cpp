// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_dll_loader.h"

#include "core/screen/win_vpl_lookup.h"

#include <array>
#include <cwchar>
#include <cwctype>

namespace satellite::screen::win {

namespace {

constexpr DWORD SEARCH_SYSTEM32 = 0x00000800UL;
constexpr DWORD SEARCH_DLL_LOAD_DIR = 0x00000100UL;
constexpr DWORD PIN_MODULE = 0x00000001UL;
constexpr DWORD PIN_MODULE_FROM_ADDRESS = 0x00000005UL;

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0U; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

// Media Foundation (RTWorkQ), D3D11/WARP, DXGI, and WinRT Graphics Capture
// spawn internal OS threadpool workers whose shutdown runs asynchronously
// after Release / MFShutdown / RoUninitialize. Pinning these core System32
// DLLs prevents FreeLibrary from unmapping them beneath exiting OS workers.
bool shouldPinSystemDll(std::wstring_view dllName) noexcept {
    return equalsIgnoreCase(dllName, L"mfplat.dll") || equalsIgnoreCase(dllName, L"d3d11.dll") ||
           equalsIgnoreCase(dllName, L"dxgi.dll") ||
           equalsIgnoreCase(dllName, L"d3dcompiler_47.dll") ||
           equalsIgnoreCase(dllName, L"d3d10warp.dll") ||
           equalsIgnoreCase(dllName, L"combase.dll") || equalsIgnoreCase(dllName, L"ole32.dll") ||
           equalsIgnoreCase(dllName, L"windows.graphics.capture.dll") ||
           equalsIgnoreCase(dllName, L"rtworkq.dll") || equalsIgnoreCase(dllName, L"mfcore.dll") ||
           equalsIgnoreCase(dllName, L"msmpeg2venc.dll") ||
           equalsIgnoreCase(dllName, L"mfh264enc.dll") ||
           equalsIgnoreCase(dllName, L"mmdevapi.dll") || equalsIgnoreCase(dllName, L"audioses.dll");
}

bool hasDisallowedChars(std::wstring_view name) noexcept {
    if (name.empty()) return true;
    for (const wchar_t c : name) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'\0') return true;
    }
    return name.find(L"..") != std::wstring_view::npos;
}

HMODULE loadPinnedSystem32Raw(const wchar_t* dllName) noexcept {
    if (dllName == nullptr || dllName[0] == L'\0') return nullptr;
    std::array<wchar_t, MAX_PATH> fullPath{};
    const UINT dirLen = GetSystemDirectoryW(fullPath.data(), static_cast<UINT>(fullPath.size()));
    if (dirLen == 0U || dirLen >= fullPath.size()) return nullptr;
    auto pos = static_cast<size_t>(dirLen);
    if (fullPath[pos - 1U] != L'\\') {
        if (pos + 1U >= fullPath.size()) return nullptr;
        fullPath[pos++] = L'\\';
    }
    const size_t nameLen = std::wcslen(dllName);
    if (pos + nameLen >= fullPath.size()) return nullptr;
    std::wmemcpy(fullPath.data() + pos, dllName, nameLen + 1U);
    HMODULE mod = LoadLibraryExW(fullPath.data(), nullptr, SEARCH_SYSTEM32);
    if (mod != nullptr) {
        HMODULE pinned = nullptr;
        (void)GetModuleHandleExW(PIN_MODULE_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(mod), &pinned);
    }
    return mod;
}

BOOL CALLBACK pinComMtaOnce(PINIT_ONCE /*initOnce*/, PVOID /*param*/, PVOID* /*context*/) noexcept {
    using CoIncrementMtaUsageFn = HRESULT(WINAPI*)(void**);
    HMODULE mod = loadPinnedSystem32Raw(L"combase.dll");
    auto* fn =
        mod != nullptr ? procAddress<CoIncrementMtaUsageFn>(mod, "CoIncrementMTAUsage") : nullptr;
    if (fn == nullptr) {
        if (mod != nullptr) FreeLibrary(mod);
        mod = loadPinnedSystem32Raw(L"ole32.dll");
        fn = mod != nullptr ? procAddress<CoIncrementMtaUsageFn>(mod, "CoIncrementMTAUsage")
                            : nullptr;
    }
    if (fn != nullptr) {
        static void* mtaCookie = nullptr;
        (void)fn(&mtaCookie);
    }
    if (mod != nullptr) FreeLibrary(mod);
    return TRUE;
}

struct MfPinParams {
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    ULONG version = 0UL;
    DWORD flags = 0UL;
};

BOOL CALLBACK pinMediaFoundationOnce(PINIT_ONCE /*initOnce*/, PVOID param,
                                     PVOID* /*context*/) noexcept {
    const auto* params = static_cast<const MfPinParams*>(param);
    if (params != nullptr && params->startup != nullptr) {
        pinWindowsComMta();
        (void)params->startup(params->version, params->flags);
        pinLoadedSystemDll(L"rtworkq.dll");
        pinLoadedSystemDll(L"mfcore.dll");
    }
    return TRUE;
}

} // namespace

std::string windowsRootDirUtf8() {
    std::array<wchar_t, MAX_PATH> buf{};
    const UINT len = GetWindowsDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (len == 0U || len >= buf.size()) return {};
    return wideToUtf8(std::wstring_view(buf.data(), len));
}

UniqueModule loadSystem32Dll(std::wstring_view dllName) {
    if (hasDisallowedChars(dllName)) return {};
    std::array<wchar_t, MAX_PATH> sysDir{};
    const UINT len = GetSystemDirectoryW(sysDir.data(), static_cast<UINT>(sysDir.size()));
    if (len == 0U || len >= sysDir.size()) return {};
    std::wstring fullPath(sysDir.data(), len);
    if (!fullPath.empty() && fullPath.back() != L'\\') fullPath.push_back(L'\\');
    fullPath.append(dllName.data(), dllName.size());
    HMODULE mod = LoadLibraryExW(fullPath.c_str(), nullptr, SEARCH_SYSTEM32);
    if (mod != nullptr && shouldPinSystemDll(dllName)) {
        HMODULE pinned = nullptr;
        (void)GetModuleHandleExW(PIN_MODULE_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(mod), &pinned);
    }
    return UniqueModule(mod);
}

void pinLoadedSystemDll(const wchar_t* dllName) noexcept {
    if (dllName == nullptr || dllName[0] == L'\0') return;
    HMODULE pinned = nullptr;
    (void)GetModuleHandleExW(PIN_MODULE, dllName, &pinned);
}

void pinWindowsComMta() noexcept {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    (void)InitOnceExecuteOnce(&once, pinComMtaOnce, nullptr, nullptr);
}

void pinWindowsMediaFoundation(HRESULT(WINAPI* mfStartup)(ULONG, DWORD), ULONG version,
                               DWORD flags) noexcept {
    if (mfStartup == nullptr) return;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    MfPinParams params{mfStartup, version, flags};
    (void)InitOnceExecuteOnce(&once, pinMediaFoundationOnce, &params, nullptr);
}

UniqueModule loadVerifiedDriverDll(const std::wstring& fullPath) {
    if (fullPath.empty()) return {};
    const size_t slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0U) return {};
    const std::string dirUtf8 = wideToUtf8(std::wstring_view(fullPath.data(), slash));
    const std::string winRoot = windowsRootDirUtf8();
    if (!isTrustedIntelDriverDir(dirUtf8, winRoot)) return {};
    return UniqueModule(
        LoadLibraryExW(fullPath.c_str(), nullptr, SEARCH_DLL_LOAD_DIR | SEARCH_SYSTEM32));
}

} // namespace satellite::screen::win

#endif
