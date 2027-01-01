// SPDX-License-Identifier: LGPL-3.0-or-later
// hermetic.h from the inside: a test program is given nothing that belongs to the person who runs
// it. What ends a run is tried in test_hermetic_refusals.cpp.
#include "hermetic.h"
#include "net/net_compat.h"
#include "plain_sockets.h"
#include "test_env.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <shlobj.h>
#else
#include <net/if.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace {

namespace fs = std::filesystem;
using satellite::test::at;
using satellite::test::datagrams;

bool isOfThisRun(const fs::path& folder) {
    return folder.string().find("satellite-test-") != std::string::npos && fs::is_directory(folder);
}

#ifdef _WIN32

bool isThePersons(HKEY user) {
    HKEY software = nullptr;
    const bool has = RegOpenKeyExW(user, L"Software", 0, KEY_READ, &software) == ERROR_SUCCESS;
    RegCloseKey(software);
    return has;
}

bool hasItsOwnAccount() { return !isThePersons(HKEY_CURRENT_USER); }

// Windows itself refuses an event of no size.
bool injectsNothing() { return SendInput(1, nullptr, 0) == 1U; }

void testTheAccount() {
    TEST("the registry is this program's own, and as empty as nobody's is");
    HKEY person = nullptr;
    RegOpenCurrentUser(KEY_READ, &person);
    EXPECT(isThePersons(person));
    EXPECT(hasItsOwnAccount());
    RegCloseKey(person);

    TEST("so are the profile folders, by either of the ways Satellite finds them");
    for (const wchar_t* variable : {L"LOCALAPPDATA", L"APPDATA", L"ProgramData"}) {
        std::wstring folder(MAX_PATH, L'\0');
        folder.resize(GetEnvironmentVariableW(variable, folder.data(), MAX_PATH));
        EXPECT(isOfThisRun(folder));
    }
    for (const KNOWNFOLDERID& known :
         {FOLDERID_LocalAppData, FOLDERID_RoamingAppData, FOLDERID_ProgramData}) {
        PWSTR folder = nullptr;
        SHGetKnownFolderPath(known, 0, nullptr, &folder);
        EXPECT(folder != nullptr && isOfThisRun(folder));
        CoTaskMemFree(folder);
    }
}

void testTheDesktop() {
    TEST("input is taken and goes nowhere");
    const uint64_t before = satellite::test::injectedInputs();
    EXPECT(injectsNothing());
    EXPECT_EQ(satellite::test::injectedInputs(), before + 1);

    TEST("a name every program sees is this one's own");
    const std::wstring name = L"Local\\SatelliteTestHermetic";
    const HANDLE made = CreateMutexW(nullptr, FALSE, name.c_str());
    const HANDLE found = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    EXPECT(made != nullptr && found == nullptr);
    CloseHandle(made);
}

#else

bool hasItsOwnAccount() {
    return isOfThisRun(satellite::test::environmentValue("HOME").value_or(""));
}

bool injectsNothing() { return true; } // no test of this system does

void testTheAccount() {
    TEST("home is this program's own, and nothing leads to the person's");
    const passwd* const person = getpwuid(getuid());
    const std::string home = satellite::test::environmentValue("HOME").value_or("");
    EXPECT(hasItsOwnAccount() && person != nullptr && home != person->pw_dir);
    EXPECT(isOfThisRun(satellite::test::environmentValue("XDG_RUNTIME_DIR").value_or("")));
    for (const char* bus : {"DBUS_SESSION_BUS_ADDRESS", "DBUS_SYSTEM_BUS_ADDRESS"}) {
        const std::string address = satellite::test::environmentValue(bus).value_or("");
        EXPECT_TELLING(address.starts_with("unix:path=" + home), bus << " " << address);
    }
#ifdef __linux__
    passwd entry{};
    passwd* found = nullptr;
    std::vector<char> room(4096);
    EXPECT(getpwuid_r(getuid(), &entry, room.data(), room.size(), &found) == 0);
    EXPECT(found != nullptr && home == found->pw_dir);
#endif
}

#endif

#ifdef _WIN32

// Nobody has touched it for two minutes. The standard library cannot say so of a folder here.
void leaveAlone(const fs::path& folder) {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER then{{now.dwLowDateTime, now.dwHighDateTime}};
    then.QuadPart -= 2ULL * 60ULL * 10'000'000ULL;
    const FILETIME written{then.LowPart, then.HighPart};
    const HANDLE handle = CreateFileW(folder.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    EXPECT(SetFileTime(handle, nullptr, nullptr, &written) != FALSE);
    CloseHandle(handle);
}

// Folders of two programs, by what Windows does with a hive's file.
std::vector<std::string> deadFolders(const fs::path& temp) {
    std::ofstream(temp / "satellite-test-1-1" / "hkcu.dat") << "a hive";
    leaveAlone(temp / "satellite-test-2-2");
    return {"satellite-test-1-1", "satellite-test-2-2"};
}

class LivingFolders {
  public:
    explicit LivingFolders(const fs::path& temp)
        : hive_(CreateFileW((temp / "satellite-test-3-3" / "hkcu.dat").c_str(), GENERIC_WRITE,
                            FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr)) {}
    ~LivingFolders() { CloseHandle(hive_); }
    LivingFolders(const LivingFolders&) = delete;
    LivingFolders& operator=(const LivingFolders&) = delete;

    // The second is still being made.
    std::vector<std::string> names{"satellite-test-3-3", "satellite-test-4-4"};

  private:
    HANDLE hive_;
};

std::vector<std::string> allFolders() {
    return {"satellite-test-1-1", "satellite-test-2-2", "satellite-test-3-3", "satellite-test-4-4"};
}

#else

// The number of a program that has come to its end.
pid_t deadProgram() {
    static const pid_t gone = [] {
        const pid_t child = fork();
        if (child == 0) _exit(0);
        int status = 0;
        waitpid(child, &status, 0);
        return child;
    }();
    return gone;
}

std::vector<std::string> deadFolders(const fs::path& /*temp*/) {
    return {"satellite-test-" + std::to_string(deadProgram()) + "-aB3xYz"};
}

struct LivingFolders {
    explicit LivingFolders(const fs::path& /*temp*/) {}

    // The second has no program's number, as older tests made them.
    std::vector<std::string> names{"satellite-test-" + std::to_string(getpid()) + "-aB3xYz",
                                   "satellite-test-123456"};
};

std::vector<std::string> allFolders() {
    std::vector<std::string> all = deadFolders({});
    for (const std::string& living : LivingFolders({}).names) all.push_back(living);
    return all;
}

#endif

void testTheDead() {
    TEST("what a program that was killed has left is cleared away, and nothing else is");
    const fs::path temp = satellite::test::ownFolder() / "temp";
    for (const std::string& name : allFolders()) {
        fs::create_directories(temp / name / "sub");
        std::ofstream(temp / name / "sub" / "file") << "left";
    }
    fs::create_directories(temp / "somebody-elses");
    const LivingFolders living(temp);
    const std::vector<std::string> dead = deadFolders(temp);
    satellite::test::clearAwayTheDead(temp);
    for (const std::string& name : dead) EXPECT_TELLING(!fs::exists(temp / name), name);
    for (const std::string& name : living.names) {
        EXPECT_TELLING(fs::exists(temp / name / "sub" / "file"), name);
    }
    EXPECT(fs::exists(temp / "somebody-elses"));

    TEST("and this program's own is among the living");
    satellite::test::clearAwayTheDead(satellite::test::ownFolder().parent_path());
    EXPECT(isOfThisRun(satellite::test::ownFolder()));
}

void testTheEnvironment() {
    TEST("nothing of the person's environment is passed on"); // CTest puts these there
    for (const char* variable : {"DISPLAY", "WAYLAND_DISPLAY", "SWAYSOCK",
                                 "HYPRLAND_INSTANCE_SIGNATURE", "SATELLITE_CONFIG_DIR"}) {
        EXPECT_TELLING(!satellite::test::environmentValue(variable), variable);
    }
}

#ifdef SATELLITE_TEST_SANITIZED
bool hearsThisPcOnly() { return true; } // the sanitizer has the network's calls
#else
bool hearsThisPcOnly() {
    netInit();
    const SOCKET everywhere = datagrams();
    const sockaddr_in any = at("0.0.0.0", 0);
    if (bind(everywhere, reinterpret_cast<const sockaddr*>(&any), sizeof(any)) != 0) return false;
#ifdef _WIN32
    sockaddr_in got{};
    int size = sizeof(got);
    const bool isKept = getsockname(everywhere, reinterpret_cast<sockaddr*>(&got), &size) == 0 &&
                        ntohl(got.sin_addr.s_addr) == INADDR_LOOPBACK;
#elif defined(__linux__)
    std::array<char, IFNAMSIZ> device{};
    socklen_t size = device.size();
    const bool isKept =
        getsockopt(everywhere, SOL_SOCKET, SO_BINDTODEVICE, device.data(), &size) == 0 &&
        std::string(device.data()) == "lo";
#else
    unsigned int device = 0;
    socklen_t size = sizeof(device);
    const bool isKept = getsockopt(everywhere, IPPROTO_IP, IP_BOUND_IF, &device, &size) == 0 &&
                        device == if_nametoindex("lo0");
#endif
    closesocket(everywhere);
    return isKept;
}
#endif

#ifdef _WIN32
void testThePortClaims() {
    TEST("a test can tell a port that was asked for alone from one that was not");
    for (const bool isClaimed : {false, true}) {
        const SOCKET one = datagrams();
        if (isClaimed) EXPECT(netClaimPortAlone(one));
        sockaddr_in here = at("127.0.0.1", 0);
        int size = sizeof(here);
        auto* const address = reinterpret_cast<sockaddr*>(&here);
        EXPECT(bind(one, address, size) == 0 && getsockname(one, address, &size) == 0);
        EXPECT_EQ(satellite::test::askedAlone(ntohs(here.sin_port)), isClaimed);
        closesocket(one);
    }
}
#endif

#ifndef _WIN32
int exitOf(const char* program) {
    std::string name = program;
    std::string argument = "--now";
    char* const arguments[] = {name.data(), argument.data(), nullptr};
    pid_t pid = 0;
    int status = -1;
    if (posix_spawnp(&pid, program, nullptr, nullptr, arguments, environ) != 0) return -1;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void testStartedPrograms() {
    TEST("a program that would be started is written down, and another runs in its place");
    satellite::test::StartedPrograms programs;
    EXPECT_EQ(exitOf("no-such-program"), 0);
    programs.instead = "false";
    EXPECT_EQ(exitOf("nor-this-one"), 1);
    EXPECT(programs.lines ==
           (std::vector<std::string>{"no-such-program --now", "nor-this-one --now"}));
}
#endif

// A static object: made before main and gone after it, when the linker wants it.
struct Bystander {
    bool isKeptApart = false;

    Bystander() noexcept {
        satellite::test::orEndRun([this] { look(); });
    }
    ~Bystander() {
        satellite::test::orEndRun([this] { look(); });
        if (!isKeptApart) satellite::test::endRun("a static object outlived the isolation");
    }
    Bystander(const Bystander&) = delete;
    Bystander& operator=(const Bystander&) = delete;

    void look() { isKeptApart = hasItsOwnAccount() && injectsNothing() && hearsThisPcOnly(); }
};
const Bystander bystander;

} // namespace

int main() {
    return satellite::test::runMain("test_hermetic", [] {
        testTheAccount();
        testTheDead();
        testTheEnvironment();
        TEST("a socket bound to every address hears this PC only");
        EXPECT(hearsThisPcOnly());
#ifdef _WIN32
        testThePortClaims();
        testTheDesktop();
#else
        testStartedPrograms();
#endif
        TEST("all of it was there before the first static object was made");
        EXPECT(bystander.isKeptApart);
    });
}
