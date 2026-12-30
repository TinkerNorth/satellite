// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <winsock2.h>
#include <windows.h>

#include <cwchar>
#include <string>

namespace satellite::win {

// A string value up to its first NUL, as Windows itself reads one. Its writer chose the byte
// count, odd ones included, so the buffer is rounded up and its own size is what the call is told.
inline std::wstring registryString(HKEY root, const wchar_t* subkey, const wchar_t* name,
                                   DWORD types = RRF_RT_REG_SZ) {
    DWORD bytes = 0;
    if (RegGetValueW(root, subkey, name, types, nullptr, nullptr, &bytes) != ERROR_SUCCESS) {
        return {};
    }
    std::wstring value((bytes + sizeof(wchar_t) - 1U) / sizeof(wchar_t), L'\0');
    bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(root, subkey, name, types, nullptr, value.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    value.resize(std::wcslen(value.c_str()));
    return value;
}

} // namespace satellite::win
