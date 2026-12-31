// SPDX-License-Identifier: LGPL-3.0-or-later
#include "run_entry.h"

#include "config.h"
#include "net/own_exe_path.h"
#include "platform/windows/win_registry.h"

#include <cwchar>
#include <filesystem>
#include <system_error>

namespace {

constexpr const wchar_t* RUN_KEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
// The literal Inno Setup writes ({#MyAppName}); keep its casing consistent across writes.
constexpr const wchar_t* ENTRY = L"Satellite";

std::wstring readEntry() {
    return satellite::win::registryString(HKEY_CURRENT_USER, RUN_KEY, ENTRY);
}

// Always the quoted absolute path: an unquoted Run-key value into
// "C:\Program Files\..." is a binary-planting vector.
void writeEntry(const std::wstring& exe) {
    const std::wstring quoted = L"\"" + exe + L"\"";
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, ENTRY, REG_SZ, quoted.c_str(),
                    static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
}

// Windows does not tell the cases of a letter in a path apart.
bool isSamePath(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

} // namespace

void setAutoStart(bool enable) {
    if (!enable) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, ENTRY);
        return;
    }
    const std::wstring exe = satellite::win::ownExePath();
    if (!exe.empty()) writeEntry(exe);
}

bool getAutoStart() {
    const std::wstring entry = readEntry();
    const std::wstring exe = satellite::win::ownExePath();
    if (exe.empty()) return !entry.empty();
    // An entry pointing at a different exe (stale/side-loaded) reads as disabled
    // so the UI doesn't lie.
    return isSamePath(lifecycle::stripQuotes(entry), exe);
}

namespace lifecycle {

std::wstring stripQuotes(const std::wstring& entry) {
    const bool isQuoted = entry.size() >= 2 && entry.front() == L'"' && entry.back() == L'"';
    return isQuoted ? entry.substr(1, entry.size() - 2) : entry;
}

bool runEntryNeedsWrite(const std::wstring& entry, const std::wstring& exe, bool targetExists) {
    return entry.empty() || isSamePath(stripQuotes(entry), exe) || !targetExists;
}

void reconcileAutoStart(bool isWanted) {
    const std::wstring exe = satellite::win::ownExePath();
    if (!isWanted || exe.empty()) return;
    const std::wstring entry = readEntry();
    std::error_code ec;
    const bool targetExists = std::filesystem::exists(stripQuotes(entry), ec);
    if (runEntryNeedsWrite(entry, exe, targetExists)) writeEntry(exe);
}

} // namespace lifecycle
