// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "core/file_util.h"
#include "net/atomic_file.h"
#include "net/own_exe_path.h"
#include "platform/windows/win_utf8.h"

#include <filesystem>

static bool configDirOverride(std::wstring& dir) {
    const DWORD needed = GetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", nullptr, 0);
    if (needed <= 1) return false;
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", value.data(), needed);
    if (written == 0 || written >= needed) return false;
    value.resize(written);
    dir = value;
    return true;
}

// SHGetKnownFolderPath (FOLDERID_*) supersedes the deprecated SHGetFolderPath (CSIDL_*).
std::string configPath() {
    std::wstring dir;
    if (configDirOverride(dir)) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return satellite::win::wideToUtf8(dir + L"\\config.json");
    }
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &raw)) &&
        (raw != nullptr)) {
        std::wstring w(raw);
        CoTaskMemFree(raw);
        w += L"\\satellite";
        std::error_code ec;
        std::filesystem::create_directories(w, ec);
        w += L"\\config.json";
        return satellite::win::wideToUtf8(w);
    }
    return "config.json";
}

bool atomicWriteFile(const std::string& path, const std::string& bytes) {
    const std::wstring wpath = satellite::win::utf8ToWide(path);
    return !wpath.empty() && satellite::atomicWriteFilePath(std::filesystem::path(wpath), bytes);
}

std::string getExeDir() {
    const std::filesystem::path folder = satellite::win::ownExePath().parent_path();
    return folder.empty() ? "." : satellite::utf8FromPath(folder);
}

std::string getCurrentDate() {
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    char buf[32];
    struct tm tm{};
    if (localtime_s(&tm, &t) != 0) return {};
    // strftime reports a date that does not fit as 0, leaving buf undefined.
    const size_t n = strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return {buf, n};
}

std::vector<std::string> systemLanguages() {
    ULONG count = 0;
    ULONG size = 0;
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) == 0) return {};
    // Each name ends in a zero, and the list in one more.
    std::wstring names(size, L'\0');
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names.data(), &size) == 0) return {};
    std::vector<std::string> out;
    for (size_t at = 0; at < names.size() && names[at] != L'\0';) {
        const std::wstring name(names.c_str() + at);
        out.push_back(satellite::win::wideToUtf8(name));
        at += name.size() + 1;
    }
    return out;
}
