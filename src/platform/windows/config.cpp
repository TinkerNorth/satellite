// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "net/atomic_file.h"
#include "platform/windows/win_utf8.h"

#include <cwchar>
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

// Value name must match the literal Inno Setup writes ({#MyAppName}); keep its
// casing consistent across writes. Value data is always the quoted absolute path:
// an unquoted Run-key value into "C:\Program Files\..." is a binary-planting vector.
static constexpr const wchar_t* kRunSubkeyW = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr const wchar_t* kRunValueNameW = L"Satellite";

static std::wstring moduleFilePathW() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768U) return {};
        buf.resize(buf.size() * 2U);
    }
}

// Tolerate either form; pre-1.0 installs wrote the value unquoted.
static std::wstring stripQuotesW(const std::wstring& s) {
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') return s.substr(1, s.size() - 2);
    return s;
}

void setAutoStart(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunSubkeyW, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable) {
        const std::wstring exe = moduleFilePathW();
        if (!exe.empty()) {
            const std::wstring q = L"\"" + exe + L"\"";
            RegSetValueExW(key, kRunValueNameW, 0, REG_SZ, reinterpret_cast<const BYTE*>(q.c_str()),
                           static_cast<DWORD>((q.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, kRunValueNameW);
    }
    RegCloseKey(key);
}

bool getAutoStart() {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunSubkeyW, kRunValueNameW, RRF_RT_REG_SZ, nullptr,
                     nullptr, &size) != ERROR_SUCCESS ||
        size < sizeof(wchar_t)) {
        return false;
    }
    std::wstring buf(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kRunSubkeyW, kRunValueNameW, RRF_RT_REG_SZ, nullptr,
                     buf.data(), &size) != ERROR_SUCCESS) {
        return false;
    }
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();

    const std::wstring self = moduleFilePathW();
    if (self.empty()) return !buf.empty();

    // A value pointing at a different exe (stale/side-loaded) reads as disabled
    // so the UI doesn't lie. Case-insensitive per Windows path rules.
    return _wcsicmp(stripQuotesW(buf).c_str(), self.c_str()) == 0;
}

std::string getExeDir() {
    const std::wstring path = moduleFilePathW();
    const auto pos = path.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? satellite::win::wideToUtf8(path.substr(0, pos)) : ".";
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
