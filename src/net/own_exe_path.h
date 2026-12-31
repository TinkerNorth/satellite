// SPDX-License-Identifier: LGPL-3.0-or-later
// Windows only. In net/ because net/ and adapters/ ask as well as platform/windows.
#pragma once

#include <winsock2.h>
#include <windows.h>

#include <filesystem>
#include <string>

namespace satellite::win {

// The path of this program, which may be longer than MAX_PATH. Empty when Windows does not say.
inline std::filesystem::path ownExePath() {
    constexpr size_t LONGEST = 32'768; // that Windows has
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const auto room = static_cast<DWORD>(path.size());
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), room);
        if (length == 0) return {};
        if (length < room) {
            path.resize(length);
            return path;
        }
        if (path.size() >= LONGEST) return {};
        path.resize(path.size() * 2U);
    }
}

} // namespace satellite::win
