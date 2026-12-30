// SPDX-License-Identifier: LGPL-3.0-or-later
// platform/windows/win_registry.h, the one reader of registry values, and what the installer leaves
// for the first start, which is read with it. The registry is this program's own (hermetic.h).
#include "hermetic.h"
#include "platform/windows/install_defaults_registry.h"
#include "platform/windows/win_registry.h"
#include "platform/windows/win_utf8.h"
#include "test_util.h"

#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>

namespace {

using satellite::win::registryDword;
using satellite::win::registryString;

constexpr const wchar_t* KEY = L"App";
constexpr const wchar_t* NAME = L"path";
constexpr LSTATUS DONE = ERROR_SUCCESS;

void write(DWORD type, const void* bytes, size_t count, const wchar_t* name = NAME) {
    const LSTATUS written =
        RegSetKeyValueW(HKEY_CURRENT_USER, KEY, name, type, bytes, static_cast<DWORD>(count));
    EXPECT_EQ(written, DONE);
}

// The text's own bytes and `more` or fewer behind them, whatever makes a well-formed value.
void writeText(std::wstring_view text, std::ptrdiff_t more = 0, DWORD type = REG_SZ) {
    std::string bytes(reinterpret_cast<const char*>(text.data()), text.size() * sizeof(wchar_t));
    bytes.resize(static_cast<size_t>(std::ssize(bytes) + more), 'Z');
    write(type, bytes.data(), bytes.size());
}

std::string read(DWORD types = RRF_RT_REG_SZ) {
    return satellite::win::wideToUtf8(registryString(HKEY_CURRENT_USER, KEY, NAME, types));
}

void testTextAsItsWriterLeftIt() {
    TEST("registryString: a value with its end, as most are written");
    writeText({L"D:\\game\0", 8});
    EXPECT_EQ(read(), std::string("D:\\game"));

    TEST("registryString: a value without an end");
    writeText(L"D:\\game");
    EXPECT_EQ(read(), std::string("D:\\game"));

    TEST("registryString: an odd byte behind the end is not part of the text");
    writeText({L"D:\\game\0", 8}, 1);
    EXPECT_EQ(read(), std::string("D:\\game"));

    TEST("registryString: half a letter at the end, and no end: the whole letters are the text");
    writeText(L"D:\\game", -1);
    EXPECT_EQ(read().substr(0, 6), std::string("D:\\gam"));

    TEST("registryString: what an earlier, longer value left behind the end is not read");
    writeText({L"D:\\game\0old name\0", 17});
    EXPECT_EQ(read(), std::string("D:\\game"));

    TEST("registryString: an empty text is one, with an end or without");
    writeText({L"\0", 1});
    EXPECT_EQ(read(), std::string());
    write(REG_SZ, "", 0);
    EXPECT_EQ(read(), std::string());

    TEST("registryString: letters of every kind, and more than any fixed buffer holds");
    const std::wstring longOne = std::wstring(5'000, L'\u65e5') + L"Jos\u00e9";
    writeText(longOne);
    EXPECT(registryString(HKEY_CURRENT_USER, KEY, NAME) == longOne);
}

void testTextThatIsNotThere() {
    TEST("registryString: nothing where there is no such value, and no such key");
    EXPECT_EQ(satellite::win::wideToUtf8(registryString(HKEY_CURRENT_USER, KEY, L"none")),
              std::string());
    EXPECT_EQ(satellite::win::wideToUtf8(registryString(HKEY_CURRENT_USER, L"None", NAME)),
              std::string());

    TEST("registryString: nothing where the value is no text");
    const DWORD number = 0x00410041; // "AA", if it were
    write(REG_DWORD, &number, sizeof(number));
    EXPECT_EQ(read(), std::string());
}

void testTextThatExpands() {
    constexpr DWORD EITHER = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
    TEST("registryString: a value that expands to less than it was ends where the expansion does");
    writeText({L"%SATELLITE_TEST_GAMES%\\game\0", 28}, 0, REG_EXPAND_SZ);
    SetEnvironmentVariableW(L"SATELLITE_TEST_GAMES", L"D:");
    EXPECT_EQ(read(EITHER), std::string("D:\\game"));

    TEST("registryString: a value that expands to more than it was is read whole");
    const std::wstring folder = L"D:\\" + std::wstring(300, L'x');
    SetEnvironmentVariableW(L"SATELLITE_TEST_GAMES", folder.c_str());
    EXPECT_EQ(read(EITHER), satellite::win::wideToUtf8(folder + L"\\game"));
    SetEnvironmentVariableW(L"SATELLITE_TEST_GAMES", nullptr);
}

// Another program writes between two calls: after the call number `at`, the value is `then`.
struct WrittenBetween {
    static inline decltype(&::RegGetValueW) real = nullptr;
    static inline int calls = 0;
    static inline int at = 0;
    static inline std::wstring then;

    static LSTATUS WINAPI call(HKEY root, LPCWSTR subkey, LPCWSTR name, DWORD types, LPDWORD type,
                               PVOID data, LPDWORD bytes) {
        const LSTATUS answer = real(root, subkey, name, types, type, data, bytes);
        if (++calls == at) writeText(then);
        return answer;
    }
    WrittenBetween() {
        real = satellite::test::replaceImport(L"advapi32.dll", "RegGetValueW", &call);
    }
    ~WrittenBetween() { satellite::test::replaceImport(L"advapi32.dll", "RegGetValueW", real); }
    WrittenBetween(const WrittenBetween&) = delete;
    WrittenBetween& operator=(const WrittenBetween&) = delete;
};

void testTextWrittenWhileItIsRead() {
    const WrittenBetween other;
    TEST("registryString: a value that has grown since it was measured is read as it is now");
    writeText(L"D:\\game");
    WrittenBetween::calls = 0;
    WrittenBetween::at = 1;
    WrittenBetween::then = L"D:\\a folder with a longer name\\game";
    EXPECT_EQ(read(), std::string("D:\\a folder with a longer name\\game"));

    TEST("registryString: and one that has shrunk ends where it ends now");
    WrittenBetween::calls = 0;
    WrittenBetween::then = L"D:\\g";
    EXPECT_EQ(read(), std::string("D:\\g"));
    WrittenBetween::at = 0;
}

void testNumbers() {
    TEST("registryDword: the number that is there, zero included");
    for (const DWORD number : {DWORD{0}, DWORD{1}, DWORD{0xFFFFFFFF}}) {
        write(REG_DWORD, &number, sizeof(number));
        const auto seen = registryDword(HKEY_CURRENT_USER, KEY, NAME);
        EXPECT(seen.has_value() && *seen == number);
    }

    TEST("registryDword: nothing where there is no such value, a text, or a wider number");
    EXPECT(!registryDword(HKEY_CURRENT_USER, KEY, L"none").has_value());
    EXPECT(!registryDword(HKEY_CURRENT_USER, L"None", NAME).has_value());
    writeText(L"1");
    EXPECT(!registryDword(HKEY_CURRENT_USER, KEY, NAME).has_value());
    const uint64_t wide = 1;
    write(REG_QWORD, &wide, sizeof(wide));
    EXPECT(!registryDword(HKEY_CURRENT_USER, KEY, NAME).has_value());
}

void testInstallDefaults() {
    using installdefaults::readInstallDefaults;
    TEST("readInstallDefaults: a missing key reads as no stamp, updates on, crash reports off");
    const auto missing = readInstallDefaults(HKEY_CURRENT_USER, L"None");
    EXPECT_EQ(missing.stamp, std::string());
    EXPECT(missing.autoCheck);
    EXPECT(!missing.crashReporting);

    TEST("readInstallDefaults: the installer's values come back as written");
    const wchar_t stamp[] = L"20261018123456-42";
    const DWORD off = 0;
    const DWORD on = 1;
    write(REG_SZ, stamp, sizeof(stamp), L"Stamp");
    write(REG_DWORD, &off, sizeof(off), L"AutoCheckUpdates");
    write(REG_DWORD, &on, sizeof(on), L"CrashReports");
    const auto written = readInstallDefaults(HKEY_CURRENT_USER, KEY);
    EXPECT_EQ(written.stamp, std::string("20261018123456-42"));
    EXPECT(!written.autoCheck);
    EXPECT(written.crashReporting);

    TEST("readInstallDefaults: a stamp of any length is read, so its choices are applied once");
    const std::wstring longStamp(200, L'7');
    write(REG_SZ, longStamp.c_str(), (longStamp.size() + 1) * sizeof(wchar_t), L"Stamp");
    EXPECT_EQ(readInstallDefaults(HKEY_CURRENT_USER, KEY).stamp, std::string(200, '7'));
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_registry", []() -> int {
        testTextAsItsWriterLeftIt();
        testTextThatIsNotThere();
        testTextThatExpands();
        testTextWrittenWhileItIsRead();
        testNumbers();
        testInstallDefaults();
        return 0;
    });
}
