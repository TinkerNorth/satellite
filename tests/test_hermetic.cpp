// SPDX-License-Identifier: LGPL-3.0-or-later
// hermetic.h from the inside: a test program is given nothing that belongs to the person who runs
// it. Given a word, the program does one thing no test may do, which has to end the run; CTest
// reads what the run says of it. None of them would do harm if it were let through.
#include "core/types.h"
#include "gamestream/gs_types.h"
#include "hermetic.h"
#include "net/net_compat.h"
#include "test_env.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <mmdeviceapi.h>
#include <shlobj.h>
#else
#include <net/if.h>
#include <pwd.h>
#include <sys/un.h>
#endif
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace {

namespace fs = std::filesystem;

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

void testTheEnvironment() {
    TEST("nothing of the person's environment is passed on"); // CTest puts these there
    for (const char* variable : {"DISPLAY", "WAYLAND_DISPLAY", "SWAYSOCK",
                                 "HYPRLAND_INSTANCE_SIGNATURE", "SATELLITE_CONFIG_DIR"}) {
        EXPECT_TELLING(!satellite::test::environmentValue(variable), variable);
    }
}

sockaddr_in at(const char* address, uint16_t port) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    inet_pton(AF_INET, address, &out.sin_addr);
    return out;
}

SOCKET datagrams() { return socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); }

int64_t listenOn(const char* address, uint16_t port) {
    const sockaddr_in to = at(address, port);
    return bind(datagrams(), reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

#ifdef SATELLITE_TEST_NETWORK_UNGUARDED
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

// More than a datagram holds, so no system would send it.
int64_t send(const char* address, uint16_t port = 9) {
    const std::vector<char> tooMuch(70'000);
    const sockaddr_in to = at(address, port);
    return sendto(datagrams(), tooMuch.data(), 70'000, 0, reinterpret_cast<const sockaddr*>(&to),
                  sizeof(to));
}

int64_t attempt(const std::string& what) {
    const sockaddr_in elsewhere = at("192.0.2.1", 9);
    if (what == "send") return send("192.0.2.1");
    if (what == "broadcast") return send("255.255.255.255");
    if (what == "multicast") return send("224.0.0.251");
    if (what == "satellite") return send("127.0.0.1", DEFAULT_UDP_PORT);
    if (what == "connect") {
        return connect(datagrams(), reinterpret_cast<const sockaddr*>(&elsewhere),
                       sizeof(elsewhere));
    }
    if (what == "listen") return listenOn("127.0.0.1", satellite::gamestream::DEFAULT_HTTP_PORT);
    if (what == "expose") return listenOn("192.0.2.1", 0); // no address of this PC
    if (what == "lookup") {
        addrinfo* found = nullptr;
        return getaddrinfo("satellite.invalid", nullptr, nullptr, &found);
    }
#ifndef _WIN32
    if (what == "desktop") { // as a compositor is reached, or a bus
        sockaddr_un theirs{};
        theirs.sun_family = AF_UNIX;
        std::string("/nowhere/sway-ipc.sock").copy(theirs.sun_path, sizeof(theirs.sun_path) - 1);
        return connect(socket(AF_UNIX, SOCK_STREAM, 0), reinterpret_cast<const sockaddr*>(&theirs),
                       sizeof(theirs));
    }
#endif
#ifdef __APPLE__
    if (what == "monitor") { // CoreGraphics makes none without a descriptor
        const id monitor = class_createInstance(objc_lookUpClass("CGVirtualDisplay"), 0);
        auto* const start = reinterpret_cast<id (*)(id, SEL, id)>(objc_msgSend);
        return start(monitor, sel_registerName("initWithDescriptor:"), nullptr) != nullptr ? 1 : 0;
    }
#endif
#ifdef _WIN32
    if (what == "onlooker") { // another thread goes on looking while the run is ended
        std::thread([] {
            while (hasItsOwnAccount()) continue;
            satellite::io::stderrWritten(std::fputs("it sees the person's registry\n", stderr));
        }).detach();
        return send("192.0.2.1");
    }
    if (what == "monitors") return SetDisplayConfig(0, nullptr, 0, nullptr, 0);
    if (what == "pen") { // found by name, as Satellite finds it
        const HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return GetProcAddress(user32, "CreateSyntheticPointerDevice") != nullptr ? 1 : 0;
    }
    if (what == "sound") {
        void* devices = nullptr;
        return CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(IMMDeviceEnumerator), &devices);
    }
#endif
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    return satellite::test::runMain("test_hermetic", [argc, argv] {
        testTheAccount();
        testTheEnvironment();
        TEST("a socket bound to every address hears this PC only");
        EXPECT(hearsThisPcOnly());
#ifdef _WIN32
        testThePortClaims();
        testTheDesktop();
#endif
        TEST("all of it was there before the first static object was made");
        EXPECT(bystander.isKeptApart);
        if (argc < 2) return;
        const std::string forbidden = argv[1];
        TEST("forbidden: " + forbidden);
        const int64_t answer = attempt(forbidden);
        EXPECT_TELLING(false, "it was let through: " << answer);
    });
}
