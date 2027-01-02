// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. The registry hive and the profile and temporary folders of a test program are its
// own, and are gone when it ends. Of the person's environment it is told a short list: a desktop, a
// bus and a sound server are found through the rest. A program that cannot have this ends before it
// can use what is the person's.
#include "before_static_objects.h"
#include "hermetic.h"
#include "test_watch.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>

#include <shlobj.h>
#else
#include <dlfcn.h>
#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <limits>

extern char** environ;
#endif

namespace {

namespace fs = std::filesystem;

void require(bool done, const char* what) {
    if (done) return;
    throw std::runtime_error(std::string("this program has no ") + what +
                             " of its own, and would use the person's");
}

// All a test program is told of the person's environment: what the system needs to run one, and
// what CI and a sanitizer ask of a test.
constexpr std::array<std::string_view, 6> KEPT = {"PATH", "LANG",       "LC_ALL",
                                                  "TERM", "SystemRoot", "windir"};
constexpr std::array<std::string_view, 7> KEPT_FAMILIES = {
    "SATELLITE_TEST_", "ASAN_", "LSAN_", "TSAN_", "UBSAN_", "LLVM_PROFILE_", "GCOV_"};

using Text = fs::path::string_type;

constexpr std::string_view FOLDER_PREFIX = "satellite-test-";

int lower(int letter) { return letter >= 'A' && letter <= 'Z' ? letter + ('a' - 'A') : letter; }

// Windows does not tell capitals apart here.
bool isKept(const Text& variable) {
    const auto begins = [&variable](std::string_view name) {
        return name.size() <= variable.size() &&
               std::equal(name.begin(), name.end(), variable.begin(),
                          [](auto one, auto other) { return lower(one) == lower(other); });
    };
    return std::ranges::any_of(KEPT_FAMILIES, begins) ||
           std::ranges::any_of(KEPT, [&](std::string_view name) {
               return name.size() == variable.size() && begins(name);
           });
}

#ifdef _WIN32

void set(const wchar_t* variable, const fs::path& value) {
    require(_wputenv_s(variable, value.c_str()) == 0, "environment");
}

std::vector<Text> environmentNames() {
    std::vector<Text> names;
    wchar_t* const all = GetEnvironmentStringsW();
    for (const wchar_t* entry = all; *entry != L'\0'; entry += Text(entry).size() + 1) {
        names.push_back(Text(entry).substr(0, Text(entry).find(L'=')));
    }
    FreeEnvironmentStringsW(all);
    return names;
}

struct Folder {
    const wchar_t* variable;
    const KNOWNFOLDERID* known; // what the shell calls it
};
constexpr std::array FOLDERS = {
    Folder{L"LOCALAPPDATA", &FOLDERID_LocalAppData},
    Folder{L"APPDATA", &FOLDERID_RoamingAppData},
    Folder{L"ProgramData", &FOLDERID_ProgramData},
    Folder{L"TEMP", nullptr},
};

constexpr const wchar_t* HIVE = L"hkcu.dat";

// Windows holds a hive's file for as long as the program lives that loaded it, so the program is
// gone where the file can be deleted. Its number in the name would not say so: Windows hands those
// out again. A folder without the file is still being made, or was cleared by half, and a minute
// tells those apart.
bool isNobodys(const fs::path& folder) {
    if (DeleteFileW((folder / HIVE).c_str()) != FALSE) return true;
    if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    std::error_code error;
    const auto touched = fs::last_write_time(folder, error);
    return !error && fs::file_time_type::clock::now() - touched > std::chrono::minutes(1);
}

bool isMissingError(DWORD error) noexcept {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

// libstdc++'s filesystem::remove_all on Windows loops for ever where another process holds a file
// inside a folder that is being cleared (such as a hive's log file while Windows unloads it).
bool removeTree(const fs::path& dir) {
    WIN32_FIND_DATAW found{};
    const HANDLE search = FindFirstFileW((dir / L"*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return isMissingError(GetLastError());
    bool isEmpty = true;
    do {
        const std::wstring_view name(found.cFileName);
        if (name == L"." || name == L"..") continue;
        const fs::path entry = dir / name;
        const bool isDir = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U;
        const bool isReparse = (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U;
        if (isDir && !isReparse) {
            isEmpty = removeTree(entry) && isEmpty;
        } else if (isDir) {
            if (RemoveDirectoryW(entry.c_str()) == FALSE && !isMissingError(GetLastError())) {
                isEmpty = false;
            }
        } else {
            if (!isReparse && (found.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0U) {
                SetFileAttributesW(entry.c_str(),
                                   found.dwFileAttributes & ~DWORD{FILE_ATTRIBUTE_READONLY});
            }
            if (DeleteFileW(entry.c_str()) == FALSE && !isMissingError(GetLastError())) {
                isEmpty = false;
            }
        }
    } while (FindNextFileW(search, &found) != FALSE);
    FindClose(search);
    if (!isEmpty) return false;
    return RemoveDirectoryW(dir.c_str()) != FALSE || isMissingError(GetLastError());
}

bool tryRemoveTree(const fs::path& dir) noexcept {
    try {
        return removeTree(dir);
    } catch (...) { return false; }
}

decltype(&::SHGetKnownFolderPath) realKnownFolder = nullptr;

// The shell takes these from the account, whatever the environment and the registry say.
HRESULT WINAPI ownKnownFolder(REFKNOWNFOLDERID id, DWORD flags, HANDLE token, PWSTR* path) {
    for (const Folder& folder : FOLDERS) {
        if (folder.known == nullptr || IsEqualGUID(id, *folder.known) == 0) continue;
        const DWORD size = GetEnvironmentVariableW(folder.variable, nullptr, 0);
        *path = static_cast<PWSTR>(CoTaskMemAlloc(size * sizeof(wchar_t)));
        if (*path == nullptr) return E_OUTOFMEMORY;
        return GetEnvironmentVariableW(folder.variable, *path, size) != 0 ? S_OK : E_FAIL;
    }
    return realKnownFolder(id, flags, token, path);
}

class OwnAccount {
  public:
    void take() {
        LARGE_INTEGER ticks{};
        QueryPerformanceCounter(&ticks);
        std::error_code error;
        const fs::path temp = fs::temp_directory_path(error);
        require(!error, "folder");
        satellite::test::clearAwayTheDead(temp);
        root_ = temp / (std::string(FOLDER_PREFIX) + std::to_string(GetCurrentProcessId()) + "-" +
                        std::to_string(ticks.QuadPart));
        require(fs::create_directory(root_, error), "folder");
        require(RegLoadAppKeyW((root_ / HIVE).c_str(), &hive_, KEY_ALL_ACCESS, REG_PROCESS_APPKEY,
                               0) == ERROR_SUCCESS &&
                    RegOverridePredefKey(HKEY_CURRENT_USER, hive_) == ERROR_SUCCESS,
                "registry");
        for (const Text& variable : environmentNames()) {
            if (!variable.empty() && !isKept(variable)) set(variable.c_str(), {});
        }
        for (const Folder& folder : FOLDERS) {
            const fs::path own = root_ / folder.variable;
            require(fs::create_directory(own, error), "profile folder");
            set(folder.variable, own);
        }
        set(L"TMP", root_ / L"TEMP");
        realKnownFolder =
            satellite::test::replaceImport(L"shell32.dll", "SHGetKnownFolderPath", &ownKnownFolder);
    }

    // Not back to the person's registry: other threads still run, and other static objects still
    // go. Below this key only Windows writes, and without it the hive stays, and so its folder.
    void giveBack() noexcept {
        HKEY nobodys = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum", 0, KEY_READ,
                          &nobodys) != ERROR_SUCCESS) {
            return;
        }
        const bool isNobodys = RegOverridePredefKey(HKEY_CURRENT_USER, nobodys) == ERROR_SUCCESS;
        RegCloseKey(nobodys);
        if (!isNobodys) return;
        RegCloseKey(hive_);
        // Windows lets go of the hive's files a moment after the hive.
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (tryRemoveTree(root_)) return;
            Sleep(10);
        }
    }

    OwnAccount() = default;
    ~OwnAccount() { giveBack(); }
    OwnAccount(const OwnAccount&) = delete;
    OwnAccount& operator=(const OwnAccount&) = delete;

    const fs::path& folder() const { return root_; }

  private:
    fs::path root_;
    HKEY hive_ = nullptr;
};

#else

void set(const char* variable, const std::string& value) {
    require(setenv(variable, value.c_str(), 1) == 0, "environment");
}

std::vector<Text> environmentNames() {
    std::vector<Text> names;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        names.push_back(Text(*entry).substr(0, Text(*entry).find('=')));
    }
    return names;
}

// The program's number is the first thing behind the prefix. Where another program has got the same
// one, the folder stays until that is gone too.
bool isNobodys(const fs::path& folder) {
    const std::string name = folder.filename().string().substr(FOLDER_PREFIX.size());
    char* end = nullptr;
    errno = 0;
    const long owner = std::strtol(name.c_str(), &end, 10);
    return errno == 0 && *end == '-' && owner > 0 &&
           owner <= static_cast<long>(std::numeric_limits<pid_t>::max()) &&
           getpgid(static_cast<pid_t>(owner)) == -1 && errno == ESRCH;
}

class OwnAccount {
  public:
    void take() {
        owner_ = getpid();
        std::error_code error;
        const fs::path temp = fs::temp_directory_path(error);
        require(!error, "folder");
        satellite::test::clearAwayTheDead(temp);
        std::string root = temp / (std::string(FOLDER_PREFIX) + std::to_string(owner_) + "-XXXXXX");
        require(mkdtemp(root.data()) != nullptr, "folder");
        root_ = root;
        for (const char* folder : {"tmp", "run"}) {
            require(fs::create_directory(root_ / folder, error), "folder");
        }
        for (const Text& variable : environmentNames()) {
            if (!isKept(variable)) require(unsetenv(variable.c_str()) == 0, "environment");
        }
        set("HOME", root);
        set("TMPDIR", root + "/tmp");
        set("XDG_RUNTIME_DIR", root + "/run");
        // A bus and a sound server that are not named are looked for in fixed places, or started.
        set("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + root + "/nobody");
        set("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + root + "/nobody");
        set("PULSE_SERVER", "unix:" + root + "/nobody");
        set("PIPEWIRE_LOG_SYSTEMD", "false"); // it would write to the person's journal
    }

    void giveBack() noexcept {
        if (getpid() != owner_) return; // a child that ends has the folder from its parent
        std::error_code error;
        fs::remove_all(root_, error);
    }

    OwnAccount() = default;
    ~OwnAccount() { giveBack(); }
    OwnAccount(const OwnAccount&) = delete;
    OwnAccount& operator=(const OwnAccount&) = delete;

    const fs::path& folder() const { return root_; }

  private:
    pid_t owner_ = 0;
    fs::path root_;
};

#endif

// Made by the first call, which is takeTheAccount's.
OwnAccount& ownAccount() {
    static OwnAccount account;
    return account;
}

void takeTheAccount() {
    satellite::test::beforeRunEnds([] { ownAccount().giveBack(); });
    satellite::test::orEndRun([] { ownAccount().take(); });
}

} // namespace

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheAccount)

const std::filesystem::path& satellite::test::ownFolder() { return ownAccount().folder(); }

void satellite::test::clearAwayTheDead(const fs::path& temp) {
#ifdef _WIN32
    WIN32_FIND_DATAW found{};
    const HANDLE search = FindFirstFileW((temp / L"satellite-test-*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
            (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
            continue;
        }
        const fs::path folder = temp / found.cFileName;
        if (isNobodys(folder)) (void)removeTree(folder);
    } while (FindNextFileW(search, &found) != FALSE);
    FindClose(search);
#else
    std::error_code error; // somebody else may clear away the same
    const fs::directory_iterator end;
    for (fs::directory_iterator at(temp, error); !error && at != end; at.increment(error)) {
        const fs::path& folder = at->path();
        const fs::path prefix(FOLDER_PREFIX);
        std::error_code ignored;
        if (folder.filename().native().starts_with(prefix.native()) &&
            at->symlink_status(ignored).type() == fs::file_type::directory && isNobodys(folder)) {
            fs::remove_all(folder, ignored);
        }
    }
#endif
}

#ifdef __linux__
// Some of Satellite's Linux code asks the password file where home is, whatever HOME says.
extern "C" int getpwuid_r(uid_t uid, struct passwd* resultbuf, char* buffer, size_t buflen,
                          struct passwd** result) {
    static const auto real =
        reinterpret_cast<decltype(&::getpwuid_r)>(dlsym(RTLD_NEXT, "getpwuid_r"));
    const int error = real(uid, resultbuf, buffer, buflen, result);
    if (error != 0 || *result == nullptr) return error;
    resultbuf->pw_dir = const_cast<char*>(ownAccount().folder().c_str());
    return 0;
}
#endif
