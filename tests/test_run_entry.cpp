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

using satellite::EntryOwner;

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
    TEST("nobody's where there is none, and switching it off changes nothing");
    EXPECT(autoStartOwner() == EntryOwner::Nobody);
    setAutoStart(false);
    EXPECT(autoStartOwner() == EntryOwner::Nobody);

    TEST("switched on, it is this program's path in quotes, however often it is said");
    setAutoStart(true);
    expectEntry(inQuotes(self()));
    setAutoStart(true);
    expectEntry(inQuotes(self()));
    EXPECT(autoStartOwner() == EntryOwner::Ours);

    TEST("switched off, it is gone");
    setAutoStart(false);
    expectEntry(L"");
    EXPECT(autoStartOwner() == EntryOwner::Nobody);
}

void testOurs() {
    std::wstring shouted = self();
    std::ranges::transform(shouted, shouted.begin(), &::towupper);

    TEST("ours in quotes, in other cases, or with an odd byte");
    for (const std::wstring& mine : {inQuotes(self()), inQuotes(shouted)}) {
        leaveEntry(mine);
        EXPECT(autoStartOwner() == EntryOwner::Ours);
    }
    leaveEntry(inQuotes(self()), 1);
    EXPECT(autoStartOwner() == EntryOwner::Ours);

    TEST("and so without quotes, which a start puts around it");
    for (const std::wstring& mine : {self(), shouted}) {
        leaveEntry(mine);
        EXPECT(autoStartOwner() == EntryOwner::OursOldForm);
        repairAutoStart(false);
        expectEntry(inQuotes(self()));
    }
}

void testAnothers() {
    for (const size_t more : {size_t{0}, size_t{1}}) {
        TEST("that of another program that is there is left alone until the person asks");
        leaveEntry(inQuotes(otherExe()), more);
        EXPECT(autoStartOwner() == EntryOwner::Another);
        repairAutoStart(true);
        repairAutoStart(false);
        setAutoStart(false);
        expectEntry(inQuotes(otherExe()));
        setAutoStart(true);
        expectEntry(inQuotes(self()));
    }

    TEST("nobody can say whose a command is that is no program alone");
    const std::wstring theirs = L"\"C:\\gone\\satellite.exe\" /min";
    leaveEntry(theirs);
    EXPECT(autoStartOwner() == EntryOwner::Another);
    repairAutoStart(true);
    setAutoStart(false);
    expectEntry(theirs);
}

void testGone() {
    TEST("that of a program that is gone is taken over at a start, if the setting is on");
    const std::wstring gone =
        inQuotes((satellite::test::ownFolder() / "gone" / "satellite.exe").wstring());
    leaveEntry(gone);
    EXPECT(autoStartOwner() == EntryOwner::Gone);
    repairAutoStart(false);
    expectEntry(gone);
    repairAutoStart(true);
    expectEntry(inQuotes(self()));

    TEST("a start makes none where there is none, whatever the setting");
    setAutoStart(false);
    repairAutoStart(true);
    repairAutoStart(false);
    expectEntry(L"");
}

void testRule() {
    const std::wstring exe = L"C:\\a\\satellite.exe";
    const struct {
        const wchar_t* entry;
        bool isThere;
        EntryOwner owner;
    } cases[] = {
        {L"", false, EntryOwner::Nobody},
        {L"\"C:\\a\\satellite.exe\"", true, EntryOwner::Ours},
        {L"\"C:\\A\\SATELLITE.EXE\"", true, EntryOwner::Ours},
        {L"C:\\a\\satellite.exe", true, EntryOwner::OursOldForm},
        {L"\"C:\\b\\satellite.exe\"", true, EntryOwner::Another},
        {L"\"C:\\b\\satellite.exe\"", false, EntryOwner::Gone},
        {L"C:\\b c\\satellite.exe", false, EntryOwner::Gone},
        {L"\"C:\\b\\satellite.exe\" /min", false, EntryOwner::Another},
        {L"C:\\b\\satellite.exe /min", false, EntryOwner::Another},
        {L".exe", false, EntryOwner::Another},
    };
    for (const auto& is : cases) {
        TEST("ownerOfRunEntry: " + satellite::win::wideToUtf8(is.entry) +
             (is.isThere ? ", which is there" : ""));
        EXPECT(lifecycle::ownerOfRunEntry(is.entry, exe, is.isThere) == is.owner);
    }
    TEST("ownerOfRunEntry: nothing is ours where Windows does not say where we are");
    EXPECT(lifecycle::ownerOfRunEntry(L"\"\"", L"", true) == EntryOwner::Another);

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
        EXPECT(autoStartOwner() == EntryOwner::Ours);
    }
    TEST("ownExePath: nothing where Windows does not say, and then no entry is written");
    setAutoStart(false);
    deepPath.clear();
    EXPECT(self().empty());
    setAutoStart(true);
    expectEntry(L"");
    replaceImport(L"kernel32.dll", "GetModuleFileNameW", real);
}

} // namespace

int main() {
    return satellite::test::runMain("test_run_entry", []() -> int {
        testSwitch();
        testOurs();
        testAnothers();
        testGone();
        testRule();
        testPathOfAnyLength();
        return 0;
    });
}
