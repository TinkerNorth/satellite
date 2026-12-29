// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#ifdef _WIN32

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

namespace satellite::screen::win {

inline std::wstring satelliteJournalPath(const wchar_t* filename) {
    wchar_t base[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::filesystem::path dir = (len > 0U && len < MAX_PATH)
                                    ? std::filesystem::path(std::wstring_view(base, len))
                                    : std::filesystem::path(L".");
    dir /= L"TinkerNorth";
    dir /= L"Satellite";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / filename).wstring();
}

inline bool isWinPidAlive(uint32_t pid) noexcept {
    if (pid == 0U) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD exitCode = 0;
    const BOOL ok = GetExitCodeProcess(h, &exitCode);
    CloseHandle(h);
    return ok != FALSE && exitCode == STILL_ACTIVE;
}

} // namespace satellite::screen::win

#endif
