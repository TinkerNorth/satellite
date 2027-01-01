// SPDX-License-Identifier: LGPL-3.0-or-later
#include "run_entry.h"

#include "config.h"
#include "net/own_exe_path.h"
#include "platform/windows/win_registry.h"

#include <cwchar>
#include <filesystem>
#include <system_error>

using satellite::EntryOwner;
using satellite::EntryStep;

namespace {

constexpr const wchar_t* RUN_KEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
// The literal Inno Setup writes ({#MyAppName}); keep its casing consistent across writes.
constexpr const wchar_t* ENTRY = L"Satellite";

// Always the quoted absolute path: an unquoted Run-key value into
// "C:\Program Files\..." is a binary-planting vector.
std::wstring quoted(const std::wstring& exe) { return L"\"" + exe + L"\""; }

// Windows does not tell the cases of a letter in a path apart.
bool isSamePath(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// A program and nothing after it, as every version of Satellite has written it.
bool isProgramAlone(const std::wstring& target) {
    constexpr size_t SUFFIX = 4;
    return target.size() > SUFFIX && target.find(L'"') == std::wstring::npos &&
           isSamePath(target.substr(target.size() - SUFFIX), L".exe");
}

void take(EntryStep step) {
    switch (step) {
    case EntryStep::Leave:
        return;
    case EntryStep::Remove:
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, ENTRY);
        return;
    case EntryStep::Write:
        break;
    }
    const std::wstring exe = satellite::win::ownExePath();
    if (exe.empty()) return;
    const std::wstring entry = quoted(exe);
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, ENTRY, REG_SZ, entry.c_str(),
                    static_cast<DWORD>((entry.size() + 1) * sizeof(wchar_t)));
}

} // namespace

EntryOwner autoStartOwner() {
    const std::wstring entry = satellite::win::registryString(HKEY_CURRENT_USER, RUN_KEY, ENTRY);
    std::error_code error; // of a drive that is not to be had, for one: nobody knows then
    const bool isGone = !std::filesystem::exists(lifecycle::stripQuotes(entry), error) && !error;
    return lifecycle::ownerOfRunEntry(entry, satellite::win::ownExePath(), !isGone);
}

void setAutoStart(bool enable) { take(satellite::entryStepOnSwitch(enable, autoStartOwner())); }

void repairAutoStart(bool isWanted) {
    take(satellite::entryStepAtStart(isWanted, autoStartOwner()));
}

namespace lifecycle {

std::wstring stripQuotes(const std::wstring& entry) {
    const bool isQuoted = entry.size() >= 2 && entry.front() == L'"' && entry.back() == L'"';
    return isQuoted ? entry.substr(1, entry.size() - 2) : entry;
}

EntryOwner ownerOfRunEntry(const std::wstring& entry, const std::wstring& exe, bool isThere) {
    if (entry.empty()) return EntryOwner::Nobody;
    if (!exe.empty() && isSamePath(entry, quoted(exe))) return EntryOwner::Ours;
    if (!exe.empty() && isSamePath(entry, exe)) return EntryOwner::OursOldForm;
    return isThere || !isProgramAlone(stripQuotes(entry)) ? EntryOwner::Another : EntryOwner::Gone;
}

} // namespace lifecycle
