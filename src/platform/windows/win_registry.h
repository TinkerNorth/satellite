// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <winsock2.h>
#include <windows.h>

#include <cwchar>
#include <optional>
#include <string>

namespace satellite::win {

// A string value up to its first NUL, as Windows itself reads one. Its writer chose the byte
// count, odd ones included, so the buffer is rounded up and its own size is what the call is told.
// Somebody may write a longer one between two calls, so it is asked for until it fits.
inline std::wstring registryString(HKEY root, const wchar_t* subkey, const wchar_t* name,
                                   DWORD types = RRF_RT_REG_SZ) {
    DWORD bytes = 0;
    if (RegGetValueW(root, subkey, name, types, nullptr, nullptr, &bytes) != ERROR_SUCCESS) {
        return {};
    }
    std::wstring value;
    LSTATUS answer = ERROR_MORE_DATA;
    while (answer == ERROR_MORE_DATA && bytes > value.size() * sizeof(wchar_t)) {
        value.assign((bytes + sizeof(wchar_t) - 1U) / sizeof(wchar_t), L'\0');
        bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
        answer = RegGetValueW(root, subkey, name, types, nullptr, value.data(), &bytes);
    }
    if (answer != ERROR_SUCCESS) return {};
    value.resize(std::wcslen(value.c_str()));
    return value;
}

// Nothing where there is no value of the name, or one that is no number.
inline std::optional<DWORD> registryDword(HKEY root, const wchar_t* subkey, const wchar_t* name) {
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    return value;
}

} // namespace satellite::win
