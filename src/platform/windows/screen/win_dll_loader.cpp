// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_dll_loader.h"

#include "core/screen/win_vpl_lookup.h"

#include <array>

namespace satellite::screen::win {

namespace {

constexpr DWORD SEARCH_SYSTEM32 = 0x00000800U;
constexpr DWORD SEARCH_DLL_LOAD_DIR = 0x00000100U;

bool hasDisallowedChars(std::wstring_view name) noexcept {
    if (name.empty()) return true;
    for (const wchar_t c : name) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'\0') return true;
    }
    return name.find(L"..") != std::wstring_view::npos;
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
    return UniqueModule(LoadLibraryExW(fullPath.c_str(), nullptr, SEARCH_SYSTEM32));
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
