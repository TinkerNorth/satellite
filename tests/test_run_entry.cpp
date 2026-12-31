// SPDX-License-Identifier: LGPL-3.0-or-later
// platform/windows/run_entry.cpp, the entry that starts Satellite with Windows, and the program's
// own path that it holds (net/own_exe_path.h). The registry is this program's own (hermetic.h).
#include "hermetic.h"
#include "net/own_exe_path.h"
#include "platform/windows/config.h"
#include "platform/windows/run_entry.h"
#include "platform/windows/win_registry.h"
#include "platform/windows/win_utf8.h"
#include "test_util.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

using lifecycle::reconcileAutoStart;
using lifecycle::runEntryNeedsWrite;

constexpr const wchar_t* RUN_KEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr LSTATUS DONE = ERROR_SUCCESS;

std::wstring entry() {
    return satellite::win::registryString(HKEY_CURRENT_USER, RUN_KEY, L"Satellite");
}

void expectEntry(const std::wstring& wanted) {
    EXPECT_EQ(satellite::win::wideToUtf8(entry()), satellite::win::wideToUtf8(wanted));
}

// `more` bytes behind the end: a writer that miscounts leaves some there.
void leaveEntry(const std::wstring& command, size_t more = 0) {
    std::string bytes(reinterpret_cast<const char*>(command.c_str()),
                      (command.size() + 1) * sizeof(wchar_t));
    bytes.resize(bytes.size() + more, 'Z');
    const LSTATUS written = RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Satellite", REG_SZ,
                                            bytes.data(), static_cast<DWORD>(bytes.size()));
    EXPECT_EQ(written, DONE);
}

std::wstring inQuotes(const std::wstring& path) { return L"\"" + path + L"\""; }

std::wstring self() { return satellite::win::ownExePath(); }

// Another Satellite, which is there.
std::wstring otherExe() {
    const std::filesystem::path other = satellite::test::ownFolder() / "other" / "satellite.exe";
    std::filesystem::create_directories(other.parent_path());
    std::ofstream(other) << "MZ";
    return other;
}

void testSwitch() {
    TEST("getAutoStart: off where there is no entry, and switching it off changes nothing");
    EXPECT(!getAutoStart());
    setAutoStart(false);
    EXPECT(!getAutoStart());

    TEST(
        "setAutoStart(true): the entry is this program's path in quotes, however often it is said");
    setAutoStart(true);
    expectEntry(inQuotes(self()));
    setAutoStart(true);
    expectEntry(inQuotes(self()));
    EXPECT(getAutoStart());

    TEST("setAutoStart(false): the entry is gone");
    setAutoStart(false);
    expectEntry(L"");
    EXPECT(!getAutoStart());
}

void testWhoseEntry() {
    std::wstring shouted = self();
    std::ranges::transform(shouted, shouted.begin(), &::towupper);

    TEST("getAutoStart: on for this program, without quotes, in other cases, or with an odd byte");
    for (const std::wstring& mine : {self(), inQuotes(self()), shouted, inQuotes(shouted)}) {
        leaveEntry(mine);
        EXPECT(getAutoStart());
    }
    leaveEntry(inQuotes(self()), 1);
    EXPECT(getAutoStart());

    TEST("getAutoStart: off for another program");
    leaveEntry(inQuotes(otherExe()));
    EXPECT(!getAutoStart());
}

void testReconcile() {
    TEST("reconcileAutoStart: a missing entry is written");
    setAutoStart(false);
    reconcileAutoStart(true);
    expectEntry(inQuotes(self()));

    TEST("reconcileAutoStart: this program's own is put in quotes");
    leaveEntry(self());
    reconcileAutoStart(true);
    expectEntry(inQuotes(self()));

    TEST("reconcileAutoStart: another program that is there keeps it, an odd byte or not");
    for (const size_t more : {size_t{0}, size_t{1}}) {
        leaveEntry(inQuotes(otherExe()), more);
        reconcileAutoStart(true);
        expectEntry(inQuotes(otherExe()));
    }

    TEST("reconcileAutoStart: one whose program is gone is written anew");
    leaveEntry(inQuotes((satellite::test::ownFolder() / "gone" / "satellite.exe").wstring()));
    reconcileAutoStart(true);
    expectEntry(inQuotes(self()));

    TEST("reconcileAutoStart: with the setting off nothing is written, and nothing is taken away");
    reconcileAutoStart(false);
    expectEntry(inQuotes(self()));
    setAutoStart(false);
    reconcileAutoStart(false);
    expectEntry(L"");
}

void testRule() {
    const std::wstring exe = L"C:\\a\\satellite.exe";
    TEST("runEntryNeedsWrite: where there is none, for this program's, and where the target is "
         "gone");
    EXPECT(runEntryNeedsWrite(L"", exe, false));
    EXPECT(runEntryNeedsWrite(L"\"C:\\A\\SATELLITE.EXE\"", exe, true));
    EXPECT(runEntryNeedsWrite(exe, exe, true));
    EXPECT(runEntryNeedsWrite(L"\"C:\\gone\\satellite.exe\"", exe, false));
    EXPECT(!runEntryNeedsWrite(L"\"C:\\other\\satellite.exe\"", exe, true));

    TEST("stripQuotes: only a matched pair comes off");
    EXPECT(lifecycle::stripQuotes(L"\"x\"") == L"x");
    EXPECT(lifecycle::stripQuotes(L"\"x") == L"\"x");
    EXPECT(lifecycle::stripQuotes(L"x") == L"x");
    EXPECT(lifecycle::stripQuotes(L"\"") == L"\"");
}

// A program in a deep folder: Windows cuts its path to the room there is, and says it is full.
std::wstring deepPath;
DWORD WINAPI cutToTheRoom(HMODULE /*module*/, LPWSTR path, DWORD room) {
    const size_t length = std::min<size_t>(deepPath.size(), room);
    std::copy_n(deepPath.begin(), length, path);
    if (length == room) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return room;
    }
    path[length] = L'\0';
    return static_cast<DWORD>(length);
}

void testPathOfAnyLength() {
    using satellite::test::replaceImport;
    auto* const real = replaceImport(L"kernel32.dll", "GetModuleFileNameW", &cutToTheRoom);
    for (const size_t length : {size_t{259}, size_t{260}, size_t{261}, size_t{5'000}}) {
        TEST("ownExePath: a path of " + std::to_string(length) + " letters is read whole");
        deepPath = L"C:\\" + std::wstring(length - 3, L'x');
        EXPECT(self() == deepPath);
        setAutoStart(true);
        expectEntry(inQuotes(deepPath));
        EXPECT(getAutoStart());
    }
    TEST("ownExePath: nothing where Windows does not say, and then no entry is written");
    deepPath.clear();
    EXPECT(self().empty());
    setAutoStart(false);
    setAutoStart(true);
    reconcileAutoStart(true);
    expectEntry(L"");
    replaceImport(L"kernel32.dll", "GetModuleFileNameW", real);
}

} // namespace

int main() {
    return satellite::test::runMain("test_run_entry", []() -> int {
        testSwitch();
        testWhoseEntry();
        testReconcile();
        testRule();
        testPathOfAnyLength();
        return 0;
    });
}
