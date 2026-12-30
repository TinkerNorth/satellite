// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. The registry hive, the profile and temporary folders and, on Linux, the desktop
// session of a test program are its own, and are gone when it ends. A program that cannot have
// them ends before it can use the person's.
#include "before_static_objects.h"
#include "hermetic.h"
#include "test_watch.h"

#include <array>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>

#include <shlobj.h>
#else
#include <dlfcn.h>
#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#endif

namespace {

namespace fs = std::filesystem;

void require(bool done, const char* what) {
    if (done) return;
    throw std::runtime_error(std::string("this program has no ") + what +
                             " of its own, and would use the person's");
}

#ifdef _WIN32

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
        root_ = fs::temp_directory_path(error) /
                (L"satellite-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                 std::to_wstring(ticks.QuadPart));
        require(!error && fs::create_directory(root_, error), "folder");
        require(RegLoadAppKeyW((root_ / L"hkcu.dat").c_str(), &hive_, KEY_ALL_ACCESS,
                               REG_PROCESS_APPKEY, 0) == ERROR_SUCCESS &&
                    RegOverridePredefKey(HKEY_CURRENT_USER, hive_) == ERROR_SUCCESS,
                "registry");
        for (const Folder& folder : FOLDERS) {
            const fs::path own = root_ / folder.variable;
            require(fs::create_directory(own, error) &&
                        _wputenv_s(folder.variable, own.c_str()) == 0,
                    "profile folder");
        }
        realKnownFolder =
            satellite::test::replaceImport(L"shell32.dll", "SHGetKnownFolderPath", &ownKnownFolder);
        // Of a developer: where their Satellite keeps its config, and where crashes are sent.
        require(_wputenv_s(L"TMP", (root_ / L"TEMP").c_str()) == 0 &&
                    _wputenv_s(L"SATELLITE_CONFIG_DIR", L"") == 0 &&
                    _wputenv_s(L"SENTRY_DSN", L"") == 0,
                "environment");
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
        std::error_code error;
        for (int attempt = 0; attempt < 100; ++attempt) {
            fs::remove_all(root_, error);
            if (!error) return;
            Sleep(10);
        }
    }

    OwnAccount() = default;
    ~OwnAccount() { giveBack(); }
    OwnAccount(const OwnAccount&) = delete;
    OwnAccount& operator=(const OwnAccount&) = delete;

  private:
    fs::path root_;
    HKEY hive_ = nullptr;
};

#else

class OwnAccount {
  public:
    void take() {
        owner_ = getpid();
        std::error_code error;
        std::string root = (fs::temp_directory_path(error) / "satellite-test-XXXXXX").string();
        require(!error && mkdtemp(root.data()) != nullptr, "folder");
        root_ = root;
        for (const char* folder : {"tmp", "run"}) {
            require(fs::create_directory(root_ / folder, error), "folder");
        }
        const std::string nobody = "unix:path=" + root + "/nobody";
        const std::string noServer = "unix:" + root + "/nobody"; // named, so none is started
        const bool said = setenv("HOME", root.c_str(), 1) == 0 &&
                          setenv("TMPDIR", (root + "/tmp").c_str(), 1) == 0 &&
                          setenv("XDG_RUNTIME_DIR", (root + "/run").c_str(), 1) == 0 &&
                          setenv("DBUS_SESSION_BUS_ADDRESS", nobody.c_str(), 1) == 0 &&
                          setenv("PULSE_SERVER", noServer.c_str(), 1) == 0;
        require(said, "environment");
        // The rest follow HOME and the runtime folder, or are the person's display and sound.
        for (const char* variable :
             {"XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_DATA_HOME", "DISPLAY",
              "WAYLAND_DISPLAY", "PIPEWIRE_REMOTE", "PIPEWIRE_RUNTIME_DIR", "SATELLITE_CONFIG_DIR",
              "SENTRY_DSN"}) {
            require(unsetenv(variable) == 0, "environment");
        }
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

    const std::string& home() const { return root_.native(); }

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

#ifdef __linux__
// Some of Satellite's Linux code asks the password file where home is, whatever HOME says.
extern "C" int getpwuid_r(uid_t uid, struct passwd* resultbuf, char* buffer, size_t buflen,
                          struct passwd** result) {
    static const auto real =
        reinterpret_cast<decltype(&::getpwuid_r)>(dlsym(RTLD_NEXT, "getpwuid_r"));
    const int error = real(uid, resultbuf, buffer, buflen, result);
    if (error != 0 || *result == nullptr) return error;
    resultbuf->pw_dir = const_cast<char*>(ownAccount().home().c_str());
    return 0;
}
#endif
