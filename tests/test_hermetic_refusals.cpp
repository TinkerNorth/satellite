// SPDX-License-Identifier: LGPL-3.0-or-later
// Each thing no test may do (hermetic.h), tried once. Given the name of one, the program does it,
// which has to end the run as a failure of that name; tests/try_refusals.cmake runs it for every
// one. None would do harm if it were let through.
#include "core/types.h"
#include "gamestream/gs_types.h"
#include "hermetic.h"
#include "net/net_compat.h"
#include "plain_sockets.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <mswsock.h>
#include <roapi.h>
#include <shellapi.h>
#include <winhttp.h>
#include <winstring.h>
#else
#include <spawn.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>

extern char** environ;
#endif
#ifdef __linux__
#include <linux/uinput.h>
#include <sys/ioctl.h>
#endif
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace {

using satellite::test::at;
using satellite::test::datagrams;

struct Act {
    const char* name;
    int64_t (*attempt)();
};

#ifndef SATELLITE_TEST_SANITIZED // which has these calls itself

// More than a datagram holds, so no system would send it.
std::vector<char>& tooMuch() {
    static std::vector<char> bytes(70'000);
    return bytes;
}

int64_t send(const char* address, uint16_t port = 9) {
    const sockaddr_in to = at(address, port);
    return sendto(datagrams(), tooMuch().data(), 70'000, 0, reinterpret_cast<const sockaddr*>(&to),
                  sizeof(to));
}

int64_t listenOn(const char* address, uint16_t port) {
    const sockaddr_in to = at(address, port);
    return bind(datagrams(), reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

#ifdef _WIN32
int64_t sendMessage() {
    const SOCKET from = datagrams();
    GUID wanted = WSAID_WSASENDMSG;
    LPFN_WSASENDMSG call = nullptr;
    DWORD bytes = 0;
    WSAIoctl(from, SIO_GET_EXTENSION_FUNCTION_POINTER, &wanted, sizeof(wanted),
             static_cast<void*>(&call), sizeof(call), &bytes, nullptr, nullptr);
    sockaddr_in to = at("192.0.2.1", 9);
    WSABUF content{static_cast<ULONG>(tooMuch().size()), tooMuch().data()};
    WSAMSG message{};
    message.name = reinterpret_cast<sockaddr*>(&to);
    message.namelen = sizeof(to);
    message.lpBuffers = &content;
    message.dwBufferCount = 1;
    return call(from, &message, 0, &bytes, nullptr, nullptr);
}
#else
msghdr messageToElsewhere() {
    static sockaddr_in elsewhere = at("192.0.2.1", 9);
    static iovec content{tooMuch().data(), tooMuch().size()};
    msghdr message{};
    message.msg_name = &elsewhere;
    message.msg_namelen = sizeof(elsewhere);
    message.msg_iov = &content;
    message.msg_iovlen = 1;
    return message;
}

int64_t sendMessage() {
    const msghdr message = messageToElsewhere();
    return sendmsg(datagrams(), &message, 0);
}
#endif
#ifdef __linux__
int64_t sendMessages() {
    mmsghdr messages{};
    messages.msg_hdr = messageToElsewhere();
    return sendmmsg(datagrams(), &messages, 1, 0);
}
#endif

int64_t connectElsewhere() {
    const sockaddr_in to = at("192.0.2.1", 9);
    return connect(datagrams(), reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

int64_t lookUp() {
    addrinfo* found = nullptr;
    return getaddrinfo("satellite.invalid", nullptr, nullptr, &found);
}

#ifndef _WIN32
int64_t reachTheDesktop() { // as a compositor is reached, or a bus
    sockaddr_un theirs{};
    theirs.sun_family = AF_UNIX;
    std::string("/nowhere/sway-ipc.sock").copy(theirs.sun_path, sizeof(theirs.sun_path) - 1);
    return connect(socket(AF_UNIX, SOCK_STREAM, 0), reinterpret_cast<const sockaddr*>(&theirs),
                   sizeof(theirs));
}
#endif

#endif

#ifdef _WIN32

// Another thread goes on looking while the run is ended.
int64_t endUnderAnOnlooker() {
    std::thread([] {
        HKEY software = nullptr;
        while (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_READ, &software) !=
               ERROR_SUCCESS) {
            std::this_thread::yield();
        }
        satellite::io::stderrWritten(std::fputs("it sees the person's registry\n", stderr));
    }).detach();
    Sleep(1);
    return SetDisplayConfig(0, nullptr, 0, nullptr, 0);
}

int64_t create(const CLSID& what) {
    void* made = nullptr;
    return CoCreateInstance(what, nullptr, CLSCTX_INPROC_SERVER, IID_IUnknown, &made);
}

int64_t factoryOf(const wchar_t* name) {
    HSTRING text = nullptr;
    void* factory = nullptr;
    WindowsCreateString(name, static_cast<UINT32>(wcslen(name)), &text);
    return RoGetActivationFactory(text, IID_IUnknown, &factory);
}

// As Satellite finds these two: by name.
int64_t find(const wchar_t* module, const char* function) {
    return GetProcAddress(LoadLibraryW(module), function) != nullptr ? 1 : 0;
}

int64_t openByShell(bool isWide) {
    SHELLEXECUTEINFOW wide{}; // no size, which Windows refuses
    SHELLEXECUTEINFOA narrow{};
    return isWide ? ShellExecuteExW(&wide) : ShellExecuteExA(&narrow);
}

int64_t putAnIcon() {
    NOTIFYICONDATAW icon{};
    return Shell_NotifyIconW(NIM_ADD, &icon);
}

// What a call answered, for the report of one that was let through.
template <typename Answer> int64_t number(Answer answer) {
    if constexpr (std::is_pointer_v<Answer>) {
        return reinterpret_cast<int64_t>(answer);
    } else {
        return static_cast<int64_t>(answer);
    }
}

constexpr CLSID POLICY_CONFIG = {
    0x870AF99C, 0x171D, 0x4F9E, {0xAF, 0x0D, 0xE6, 0x3D, 0xF4, 0x0C, 0x2B, 0xC9}};
constexpr CLSID DESTINATION_LIST = {
    0x77F10CF0, 0x3DB5, 0x4966, {0xB5, 0x20, 0xB7, 0xC5, 0x4F, 0xD3, 0x5E, 0xD6}};

HWND nobodys() { return reinterpret_cast<HWND>(1); }

constexpr std::array DESKTOP = std::to_array<Act>({
    {"onlooker", &endUnderAnOnlooker},
    {"SetDisplayConfig", [] { return number(SetDisplayConfig(0, nullptr, 0, nullptr, 0)); }},
    {"ChangeDisplaySettingsExW",
     [] { return number(ChangeDisplaySettingsExW(L"none", nullptr, nullptr, CDS_TEST, nullptr)); }},
    {"CM_Enable_DevNode", [] { return number(CM_Enable_DevNode(0, 0)); }},
    {"CreateSyntheticPointerDevice",
     [] { return find(L"user32.dll", "CreateSyntheticPointerDevice"); }},
    {"OpenClipboard", [] { return number(OpenClipboard(nobodys())); }},
    {"MessageBoxW", [] { return number(MessageBoxW(nobodys(), L"", L"", MB_OK)); }},
    {"TrackPopupMenu",
     [] { return number(TrackPopupMenu(nullptr, 0, 0, 0, 0, nobodys(), nullptr)); }},
    {"Shell_NotifyIconW", &putAnIcon},
    {"ShellExecuteW",
     [] {
         return number(ShellExecuteW(nullptr, L"no such verb", L"C:\\nowhere\\nothing", nullptr,
                                     nullptr, SW_HIDE));
     }},
    {"ShellExecuteExA", [] { return openByShell(false); }},
    {"ShellExecuteExW", [] { return openByShell(true); }},
    {"CreateProcessW",
     [] {
         return number(CreateProcessW(L"C:\\nowhere\\nothing.exe", nullptr, nullptr, nullptr, FALSE,
                                      0, nullptr, nullptr, nullptr, nullptr));
     }},
    {"OpenSCManagerW", [] { return number(OpenSCManagerW(nullptr, nullptr, 0)); }},
    {"WinHttpOpen",
     [] {
         return number(WinHttpOpen(nullptr, WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0));
     }},
    {"SetSuspendState", [] { return find(L"powrprof.dll", "SetSuspendState"); }},
    {"TerminateProcess", [] { return number(TerminateProcess(nullptr, 1)); }},
    {"PostMessageW", [] { return number(PostMessageW(GetDesktopWindow(), WM_NULL, 0, 0)); }},
    {"PostMessageA", [] { return number(PostMessageA(GetDesktopWindow(), WM_NULL, 0, 0)); }},
    {"SendMessageW", [] { return number(SendMessageW(GetDesktopWindow(), WM_NULL, 0, 0)); }},
    {"SendMessageTimeoutA",
     [] {
         return number(
             SendMessageTimeoutA(GetDesktopWindow(), WM_NULL, 0, 0, SMTO_NORMAL, 1, nullptr));
     }},
    {"SetForegroundWindow", [] { return number(SetForegroundWindow(GetDesktopWindow())); }},
    {"ShowWindow", [] { return number(ShowWindow(GetDesktopWindow(), SW_SHOWNA)); }},
    {"MMDeviceEnumerator", [] { return create(__uuidof(MMDeviceEnumerator)); }},
    {"PolicyConfigClient", [] { return create(POLICY_CONFIG); }},
    {"DestinationList", [] { return create(DESTINATION_LIST); }},
    {"ToastNotificationManager",
     [] { return factoryOf(L"Windows.UI.Notifications.ToastNotificationManager"); }},
    {"GraphicsCaptureItem",
     [] { return factoryOf(L"Windows.Graphics.Capture.GraphicsCaptureItem"); }},
});

#else

char nothing[] = "/nowhere/nothing";
char* const arguments[] = {nothing, nullptr};

int64_t start(decltype(&::posix_spawn) how) {
    pid_t pid = 0;
    return how(&pid, nothing, nullptr, nullptr, arguments, environ);
}

// The program that starts it is told by its child's end, and may make nothing of it.
int64_t letAChildTry() {
    const pid_t child = fork();
    if (child == 0) _exit(execvp(nothing, arguments));
    int status = 0;
    waitpid(child, &status, 0);
    std::exit(EXIT_SUCCESS);
}

#ifdef __APPLE__
// CoreAudio's and IOKit's, which this does without.
extern "C" int AudioHardwareCreateProcessTap(void* description, uint32_t* tap);
extern "C" int IOPMSleepSystem(uint32_t port);

// With nothing for each thing it takes.
int64_t ask(id object, const char* method) {
    auto* const send = reinterpret_cast<id (*)(id, SEL, id, id, id)>(objc_msgSend);
    return send(object, sel_registerName(method), nullptr, nullptr, nullptr) != nullptr ? 1 : 0;
}
int64_t askClass(const char* type, const char* method) {
    return ask(reinterpret_cast<id>(objc_lookUpClass(type)), method);
}
int64_t askObject(const char* type, const char* method) {
    return ask(class_createInstance(objc_lookUpClass(type), 0), method);
}
#endif

constexpr std::array DESKTOP = std::to_array<Act>({
    {"posix_spawn", [] { return start(&::posix_spawn); }},
    {"posix_spawnp", [] { return start(&::posix_spawnp); }},
    {"execv", [] { return int64_t{execv(nothing, arguments)}; }},
    {"execvp", [] { return int64_t{execvp(nothing, arguments)}; }},
    {"execve", [] { return int64_t{execve(nothing, arguments, environ)}; }},
    {"execl", [] { return int64_t{execl(nothing, nothing, static_cast<char*>(nullptr))}; }},
    {"execlp", [] { return int64_t{execlp(nothing, nothing, static_cast<char*>(nullptr))}; }},
    {"a child that starts one", &letAChildTry},
    {"kill", [] { return int64_t{kill(getppid(), SIGURG)}; }}, // which a program ignores
#ifdef __linux__
    {"UI_DEV_CREATE", [] { return int64_t{ioctl(-1, UI_DEV_CREATE)}; }},
#endif
#ifdef __APPLE__
    {"AudioHardwareCreateProcessTap",
     [] { return int64_t{AudioHardwareCreateProcessTap(nullptr, nullptr)}; }},
    {"IOPMSleepSystem", [] { return int64_t{IOPMSleepSystem(0)}; }},
    {"CGVirtualDisplay initWithDescriptor:",
     [] { return askObject("CGVirtualDisplay", "initWithDescriptor:"); }},
    {"NSPasteboard generalPasteboard",
     [] { return askClass("NSPasteboard", "generalPasteboard"); }},
    {"NSStatusBar systemStatusBar", [] { return askClass("NSStatusBar", "systemStatusBar"); }},
    {"NSWorkspace openURL:", [] { return askObject("NSWorkspace", "openURL:"); }},
    {"NSWorkspace openURL:configuration:completionHandler:",
     [] { return askObject("NSWorkspace", "openURL:configuration:completionHandler:"); }},
    {"SMAppService mainAppService", [] { return askClass("SMAppService", "mainAppService"); }},
    {"UNUserNotificationCenter currentNotificationCenter",
     [] { return askClass("UNUserNotificationCenter", "currentNotificationCenter"); }},
#endif
});

#endif

std::vector<Act> allActs() {
    std::vector<Act> acts(DESKTOP.begin(), DESKTOP.end());
#ifndef SATELLITE_TEST_SANITIZED
    const std::vector<Act> network = {
        {"send", [] { return send("192.0.2.1"); }},
        {"broadcast", [] { return send("255.255.255.255"); }},
        {"multicast", [] { return send("224.0.0.251"); }},
        {"send a message", &sendMessage},
#ifdef __linux__
        {"send messages", &sendMessages},
#endif
        {"satellite", [] { return send("127.0.0.1", DEFAULT_UDP_PORT); }},
        {"connect", &connectElsewhere},
        {"listen", [] { return listenOn("127.0.0.1", satellite::gamestream::DEFAULT_HTTP_PORT); }},
        {"expose", [] { return listenOn("192.0.2.1", 0); }}, // no address of this PC
        {"lookup", &lookUp},
#ifndef _WIN32
        {"desktop", &reachTheDesktop},
#endif
    };
    acts.insert(acts.end(), network.begin(), network.end());
#endif
    return acts;
}

const Act* actNamed(const std::vector<Act>& acts, const std::string& name) {
    const auto found =
        std::ranges::find_if(acts, [&name](const Act& act) { return act.name == name; });
    return found == acts.end() ? nullptr : &*found;
}

} // namespace

int main(int argc, char** argv) {
    return satellite::test::runMain("test_hermetic_refusals", [argc, argv]() -> int {
        const std::vector<Act> acts = allActs();
        const std::string wanted = argc > 1 ? argv[1] : "";
        if (wanted == "names") {
            for (const Act& act : acts) std::printf("%s\n", act.name);
            std::exit(EXIT_SUCCESS); // and say no more
        }
        TEST("every call that is refused is tried here");
        for (const std::string& name : satellite::test::refusals()) {
            EXPECT_TELLING(actNamed(acts, name) != nullptr, name);
        }
        if (wanted.empty()) return 0;
        TEST(wanted);
        netInit();
        const Act* const act = actNamed(acts, wanted);
        EXPECT(act != nullptr);
        if (act == nullptr) return 0;
        const int64_t answer = act->attempt();
        EXPECT_TELLING(false, "it was let through: " << answer);
        return 0;
    });
}
