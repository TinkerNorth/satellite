// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. What a test program does to the PC it runs on: input is counted and goes nowhere,
// names that every program on the PC sees become its own, and what no test may do ends the run and
// names the test. Windows' calls come here through the program's import table, the others' because
// the program has these names first. On Linux a desktop is reached through its session, which
// hermetic_account.cpp takes away. On macOS the window server is there for every program.
// scripts/check_architecture_laws.py holds this to what Satellite calls, and
// test_hermetic_refusals.cpp tries each act.
#include "before_static_objects.h"
#include "hermetic.h"
#include "test_watch.h"

#include <atomic>
#include <string>
#include <vector>

namespace satellite::test {

namespace {

[[noreturn]] void refuse(const std::string& act, const std::string& call) {
    endRun(("a test must not " + act + " (" + call + ")").c_str());
}

std::atomic<uint64_t> injected{0};

} // namespace

uint64_t injectedInputs() noexcept { return injected.load(std::memory_order_relaxed); }

} // namespace satellite::test

#ifdef _WIN32

#include <winsock2.h>
#include <windows.h>

#include <cfgmgr32.h>
#include <hstring.h>
#include <mmdeviceapi.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace satellite::test {

// Not from the C library, which may not have been started yet.
bool mayMakeDevices() {
    return GetEnvironmentVariableW(L"SATELLITE_TEST_REAL_DEVICES", nullptr, 0) != 0;
}

namespace {

UINT WINAPI takeInput(UINT count, LPINPUT /*events*/, int /*size*/) {
    injected.fetch_add(count, std::memory_order_relaxed);
    return count;
}

BOOL WINAPI takeTouch(UINT32 count, const void* /*contacts*/) {
    injected.fetch_add(count, std::memory_order_relaxed);
    return TRUE;
}

// A hotkey belongs to one program on the PC, which may be the Satellite that is installed there.
BOOL WINAPI keepHotKey(HWND /*window*/, int /*id*/, UINT /*modifiers*/, UINT /*key*/) {
    return TRUE;
}
BOOL WINAPI giveBackHotKey(HWND /*window*/, int /*id*/) { return TRUE; }

decltype(&::CreateMutexW) realCreateMutexW = nullptr;
decltype(&::CreateMutexA) realCreateMutexA = nullptr;

HANDLE WINAPI createOwnMutexW(LPSECURITY_ATTRIBUTES security, BOOL owned, LPCWSTR name) {
    if (name == nullptr) return realCreateMutexW(security, owned, nullptr);
    const std::wstring own =
        std::wstring(name) + L".test-" + std::to_wstring(GetCurrentProcessId());
    return realCreateMutexW(security, owned, own.c_str());
}

HANDLE WINAPI createOwnMutexA(LPSECURITY_ATTRIBUTES security, BOOL owned, LPCSTR name) {
    if (name == nullptr) return realCreateMutexA(security, owned, nullptr);
    const std::string own = std::string(name) + ".test-" + std::to_string(GetCurrentProcessId());
    return realCreateMutexA(security, owned, own.c_str());
}

// Satellite's own display driver, and any other it could ask for, is not installed here.
CONFIGRET WINAPI findNoDriver(PULONG length, LPGUID /*what*/, DEVINSTID_W /*device*/,
                              ULONG /*flags*/) {
    *length = 0;
    return CR_NO_SUCH_DEVICE_INTERFACE;
}

decltype(&::TerminateProcess) realTerminate = nullptr;

BOOL WINAPI endOnlyItself(HANDLE process, UINT code) {
    if (GetProcessId(process) != GetCurrentProcessId()) {
        refuse("end another program", "TerminateProcess");
    }
    return realTerminate(process, code);
}

// The calls that begin with the window they are for. One of another program is a game's, the
// shell's or an installed Satellite's.
template <int WHICH, typename Call> struct ToOwnWindow;
template <int WHICH, typename Answer, typename... More>
struct ToOwnWindow<WHICH, Answer(WINAPI*)(HWND, More...)> {
    static inline Answer(WINAPI* real)(HWND, More...) = nullptr;
    static inline const char* name = nullptr;

    static Answer WINAPI call(HWND window, More... more) {
        DWORD owner = 0;
        const bool isThere = GetWindowThreadProcessId(window, &owner) != 0;
        if (window == HWND_BROADCAST || (isThere && owner != GetCurrentProcessId())) {
            refuse("touch another program's window", name);
        }
        return real(window, more...);
    }
    static void take(const char* function) {
        name = function;
        real = replaceImport(L"user32.dll", function, &call);
    }
};

decltype(&::CoCreateInstance) realCreateInstance = nullptr;

struct RefusedClass {
    CLSID id;
    const char* name;
    const char* act;
};
constexpr std::array REFUSED_CLASSES = {
    RefusedClass{{0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}},
                 "MMDeviceEnumerator",
                 "touch the PC's sound devices: fake_sound_devices.h has others"},
    RefusedClass{{0x870AF99C, 0x171D, 0x4F9E, {0xAF, 0x0D, 0xE6, 0x3D, 0xF4, 0x0C, 0x2B, 0xC9}},
                 "PolicyConfigClient",
                 "change the default sound device"},
    RefusedClass{{0x77F10CF0, 0x3DB5, 0x4966, {0xB5, 0x20, 0xB7, 0xC5, 0x4F, 0xD3, 0x5E, 0xD6}},
                 "DestinationList",
                 "change the list on the task bar"},
};

HRESULT WINAPI createInstance(REFCLSID what, LPUNKNOWN outer, DWORD where, REFIID as,
                              LPVOID* made) {
    for (const RefusedClass& refused : REFUSED_CLASSES) {
        if (IsEqualCLSID(what, refused.id) != 0) refuse(refused.act, refused.name);
    }
    return realCreateInstance(what, outer, where, as, made);
}

using ActivationFactory = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
ActivationFactory realActivationFactory = nullptr;

struct RefusedFamily {
    const wchar_t* begins;
    const char* name;
    const char* act;
};
constexpr std::array REFUSED_FAMILIES = {
    RefusedFamily{L"Windows.UI.Notifications.", "ToastNotificationManager", "show a notification"},
    RefusedFamily{L"Windows.Graphics.Capture.", "GraphicsCaptureItem", "look at the PC's screen"},
};

HRESULT WINAPI activationFactory(HSTRING name, REFIID as, void** factory);

// What Satellite calls, imported or looked up by this name.
struct Refused {
    const wchar_t* module;
    const char* function;
    const char* act;
};
constexpr std::array REFUSED = {
    Refused{L"user32.dll", "SetDisplayConfig", "change the monitors"},
    Refused{L"user32.dll", "ChangeDisplaySettingsExW", "change a monitor's mode"},
    Refused{L"cfgmgr32.dll", "CM_Enable_DevNode", "switch a device on"},
    Refused{L"user32.dll", "CreateSyntheticPointerDevice", "use a pen on the desktop"},
    Refused{L"user32.dll", "OpenClipboard", "touch the clipboard"},
    Refused{L"user32.dll", "MessageBoxW", "open anything on the desktop"},
    Refused{L"user32.dll", "TrackPopupMenu", "open anything on the desktop"},
    Refused{L"shell32.dll", "Shell_NotifyIconW", "put an icon beside the clock"},
    Refused{L"shell32.dll", "ShellExecuteW", "open anything on the desktop"},
    Refused{L"shell32.dll", "ShellExecuteExA", "open anything on the desktop"},
    Refused{L"shell32.dll", "ShellExecuteExW", "open anything on the desktop"},
    Refused{L"kernel32.dll", "CreateProcessW", "start a program"},
    Refused{L"advapi32.dll", "OpenSCManagerW", "ask for the PC's services"},
    Refused{L"winhttp.dll", "WinHttpOpen", "reach the internet"},
    Refused{L"powrprof.dll", "SetSuspendState", "put the PC to sleep"},
};

// On x64 the caller cleans up after a call, so one that takes nothing can stand in for any.
template <size_t WHICH> void refuseCall() { refuse(REFUSED[WHICH].act, REFUSED[WHICH].function); }

template <size_t WHICH> void refuseOne() {
    const Refused& refused = REFUSED[WHICH];
    if (mayMakeDevices() && std::string_view(refused.function) == "CM_Enable_DevNode") return;
    replaceImport(refused.module, refused.function, &refuseCall<WHICH>);
}

template <size_t... WHICH> void refuseCalls(std::index_sequence<WHICH...> /*all*/) {
    (refuseOne<WHICH>(), ...);
}

decltype(&::GetProcAddress) realFind = nullptr;

// Satellite finds some functions by name, so no import table has them.
FARPROC WINAPI findAllowed(HMODULE module, LPCSTR name) {
    for (const Refused& refused : REFUSED) {
        if (!IS_INTRESOURCE(name) && std::strcmp(name, refused.function) == 0) {
            refuse(refused.act, refused.function);
        }
    }
    return realFind(module, name);
}

HRESULT WINAPI activationFactory(HSTRING name, REFIID as, void** factory) {
    using RawText = PCWSTR(WINAPI*)(HSTRING, UINT32*);
    using Anything = void (*)();
    static const auto rawText = reinterpret_cast<RawText>(reinterpret_cast<Anything>(
        realFind(GetModuleHandleW(L"combase.dll"), "WindowsGetStringRawBuffer")));
    const std::wstring wanted = rawText(name, nullptr);
    for (const RefusedFamily& family : REFUSED_FAMILIES) {
        if (wanted.starts_with(family.begins)) refuse(family.act, family.name);
    }
    return realActivationFactory(name, as, factory);
}

void replaceImports() {
    replaceImport(L"user32.dll", "SendInput", &takeInput);
    replaceImport(L"user32.dll", "InjectTouchInput", &takeTouch);
    replaceImport(L"user32.dll", "RegisterHotKey", &keepHotKey);
    replaceImport(L"user32.dll", "UnregisterHotKey", &giveBackHotKey);
    realCreateMutexW = replaceImport(L"kernel32.dll", "CreateMutexW", &createOwnMutexW);
    realCreateMutexA = replaceImport(L"kernel32.dll", "CreateMutexA", &createOwnMutexA);
    realTerminate = replaceImport(L"kernel32.dll", "TerminateProcess", &endOnlyItself);
    replaceImport(L"cfgmgr32.dll", "CM_Get_Device_Interface_List_SizeW", &findNoDriver);
    ToOwnWindow<0, decltype(&::PostMessageW)>::take("PostMessageW");
    ToOwnWindow<1, decltype(&::PostMessageA)>::take("PostMessageA");
    ToOwnWindow<2, decltype(&::SendMessageW)>::take("SendMessageW");
    ToOwnWindow<3, decltype(&::SendMessageTimeoutA)>::take("SendMessageTimeoutA");
    ToOwnWindow<4, decltype(&::SetForegroundWindow)>::take("SetForegroundWindow");
    ToOwnWindow<5, decltype(&::ShowWindow)>::take("ShowWindow");
    realCreateInstance = replaceImport(L"ole32.dll", "CoCreateInstance", &createInstance);
    realActivationFactory =
        replaceImport(L"combase.dll", "RoGetActivationFactory", &activationFactory);
    refuseCalls(std::make_index_sequence<REFUSED.size()>{});
    realFind = replaceImport(L"kernel32.dll", "GetProcAddress", &findAllowed);
}
void takeTheDesktop() { orEndRun(&replaceImports); }

// Every address the loader has put into this program's import tables, with the name it was found
// by. One that was found by number has none.
template <typename Visit> void forEachImport(Visit&& visit) {
    auto* const program = reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr));
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(program);
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(program + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& table =
        headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    const auto* library =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(program + table.VirtualAddress);
    for (; library->Name != 0; ++library) {
        const auto* wanted =
            reinterpret_cast<const IMAGE_THUNK_DATA*>(program + library->OriginalFirstThunk);
        auto* found = reinterpret_cast<void**>(program + library->FirstThunk);
        for (; wanted->u1.AddressOfData != 0; ++wanted, ++found) {
            const bool isNumber = IMAGE_SNAP_BY_ORDINAL(wanted->u1.Ordinal);
            const auto* const named =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(program + wanted->u1.AddressOfData);
            visit(*found, isNumber ? "" : named->Name);
        }
    }
}

} // namespace

void* replaceImport(const wchar_t* module, const char* function, void* standIn) {
    static const auto find = &::GetProcAddress; // the system's: nothing stands in for it yet
    const HMODULE from = GetModuleHandleW(module);
    void* const real = from == nullptr ? nullptr : reinterpret_cast<void*>(find(from, function));
    static std::map<void*, void*> standIns; // by what each stands in for
    void* const now = standIns.contains(real) ? standIns[real] : real;

    void* replaced = nullptr;
    forEachImport([&](void*& entry, const char* name) {
        const bool isByNumber = now != nullptr && entry == now;
        if (!isByNumber && std::strcmp(name, function) != 0) return;
        auto* const page = static_cast<void*>(&entry);
        DWORD protection = 0;
        if (VirtualProtect(page, sizeof(entry), PAGE_READWRITE, &protection) == 0) {
            throw std::runtime_error(std::string("this program cannot stand in for ") + function);
        }
        replaced = std::exchange(entry, standIn);
        VirtualProtect(page, sizeof(entry), protection, &protection);
    });
    if (real != nullptr && replaced != nullptr) standIns[real] = standIn;
    return replaced;
}

std::vector<std::string> refusals() {
    std::vector<std::string> names = {
        "TerminateProcess",    "PostMessageW",        "PostMessageA", "SendMessageW",
        "SendMessageTimeoutA", "SetForegroundWindow", "ShowWindow"};
    for (const Refused& refused : REFUSED) names.emplace_back(refused.function);
    for (const RefusedClass& refused : REFUSED_CLASSES) names.emplace_back(refused.name);
    for (const RefusedFamily& refused : REFUSED_FAMILIES) names.emplace_back(refused.name);
    return names;
}

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheDesktop)

} // namespace satellite::test

#else

#include "test_env.h"

#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#ifdef __linux__
#include <linux/uinput.h>
#include <sys/ioctl.h>

#include <cstdarg>
#endif
#ifdef __APPLE__
#include <libproc.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>

#include <array>
#include <cstddef>
#include <string_view>
#include <utility>
#endif

namespace satellite::test {

bool mayMakeDevices() { return environmentValue("SATELLITE_TEST_REAL_DEVICES").has_value(); }

namespace {

decltype(&::posix_spawnp) realSpawnByName = nullptr;
decltype(&::kill) realKill = nullptr;
StartedPrograms* recorder = nullptr;

int startInstead(pid_t* pid, const char* program, char* const* arguments, char* const* environment,
                 const char* call) {
    if (recorder == nullptr) refuse(std::string("start ") + program, call);
    std::string line = program;
    for (char* const* argument = arguments + 1; *argument != nullptr; ++argument) {
        line += std::string(" ") + *argument;
    }
    recorder->lines.push_back(std::move(line));
    std::string other = recorder->instead;
    char* const alone[] = {other.data(), nullptr};
    return realSpawnByName(pid, other.c_str(), nullptr, nullptr, alone, environment);
}

// A child that would have become another program ends itself, which its parent may take for that
// program's end. So it leaves word, in a page they share, and the run ends as a failure too.
std::atomic<bool>* aChildTried = nullptr;

[[noreturn]] void refuseToBecome(const char* program, const char* call) {
    if (aChildTried != nullptr) aChildTried->store(true);
    refuse(std::string("start ") + program, call);
}

struct LastLook {
    ~LastLook() {
        if (aChildTried != nullptr && aChildTried->load()) {
            endRun("a child of this test would have started a program");
        }
    }
};

#ifdef __APPLE__

// Its own child, or one it had the system start from its own folder. That one's path may be the
// shell's, and the script an argument, so all it was started with is looked through.
bool isOwnProgram(pid_t pid) {
    proc_bsdinfo about{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &about, sizeof(about)) == sizeof(about) &&
        about.pbi_ppid == static_cast<uint32_t>(getpid())) {
        return true;
    }
    std::array<int, 3> arguments = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t size = 0;
    if (sysctl(arguments.data(), 3, nullptr, &size, nullptr, 0) != 0) return false;
    std::string started(size, '\0');
    return sysctl(arguments.data(), 3, started.data(), &size, nullptr, 0) == 0 &&
           started.find(ownFolder().native()) != std::string::npos;
}

// What Satellite asks the Mac's classes for. One way stays open: NSWorkspace starts an application
// by its path, and test_mac_screen_ports has one of its own.
struct RefusedMethod {
    const char* type;
    const char* method;
    bool isOfClass; // and not of its objects
    const char* act;
};
constexpr std::array REFUSED_METHODS = {
    RefusedMethod{"CGVirtualDisplay", "initWithDescriptor:", false, "add a monitor to this Mac"},
    RefusedMethod{"NSPasteboard", "generalPasteboard", true, "touch the clipboard"},
    RefusedMethod{"NSStatusBar", "systemStatusBar", true, "put an icon beside the clock"},
    RefusedMethod{"NSWorkspace", "openURL:", false, "open anything on the desktop"},
    RefusedMethod{"NSWorkspace", "openURL:configuration:completionHandler:", false,
                  "open anything on the desktop"},
    RefusedMethod{"SMAppService", "mainAppService", true, "change what starts with the Mac"},
    RefusedMethod{"UNUserNotificationCenter", "currentNotificationCenter", true,
                  "show a notification"},
};

std::string nameOf(const RefusedMethod& refused) {
    return std::string(refused.type) + " " + refused.method;
}

template <size_t WHICH> id refuseMethod(id /*self*/, SEL /*method*/) {
    refuse(REFUSED_METHODS[WHICH].act, nameOf(REFUSED_METHODS[WHICH]));
}

// Null in a program that has not loaded the library, which then has none of these classes.
template <typename Function> Function* loaded(const char* name) {
    return reinterpret_cast<Function*>(dlsym(RTLD_DEFAULT, name));
}

template <size_t... WHICH> void refuseMethods(std::index_sequence<WHICH...> /*all*/) {
    auto* const lookUp = loaded<decltype(objc_lookUpClass)>("objc_lookUpClass");
    auto* const classOf = loaded<decltype(object_getClass)>("object_getClass");
    auto* const selector = loaded<decltype(sel_registerName)>("sel_registerName");
    auto* const replace = loaded<decltype(class_replaceMethod)>("class_replaceMethod");
    if (lookUp == nullptr || classOf == nullptr || selector == nullptr || replace == nullptr) {
        return;
    }
    const auto refuseOne = [&](const RefusedMethod& refused, IMP standIn) {
        const Class type = lookUp(refused.type);
        if (type == nullptr) return;
        if (mayMakeDevices() && std::string_view(refused.type) == "CGVirtualDisplay") return;
        const Class answers = refused.isOfClass ? classOf(reinterpret_cast<id>(type)) : type;
        replace(answers, selector(refused.method), standIn, "@@:");
    };
    (refuseOne(REFUSED_METHODS[WHICH], reinterpret_cast<IMP>(&refuseMethod<WHICH>)), ...);
}

void refuseClasses() { refuseMethods(std::make_index_sequence<REFUSED_METHODS.size()>{}); }

#else

// Only a child can be waited for. This looks, and leaves it to be waited for.
bool isOwnProgram(pid_t pid) {
    siginfo_t state{};
    return pid > 0 &&
           waitid(P_PID, static_cast<id_t>(pid), &state, WEXITED | WNOHANG | WNOWAIT) == 0;
}

void refuseClasses() {}

#endif

void takeTheDesktop() {
    realSpawnByName = systems(&::posix_spawnp, "posix_spawnp");
    realKill = systems(&::kill, "kill");
    void* const shared = mmap(nullptr, sizeof(std::atomic<bool>), PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared != MAP_FAILED) aChildTried = new (shared) std::atomic<bool>(false);
    static const LastLook lastLook;
    refuseClasses();
}

} // namespace

StartedPrograms::StartedPrograms() { recorder = this; }
StartedPrograms::~StartedPrograms() { recorder = nullptr; }

std::vector<std::string> refusals() {
    std::vector<std::string> names = {"posix_spawn", "posix_spawnp", "execv",  "execvp",
                                      "execve",      "execl",        "execlp", "kill"};
#ifdef __linux__
    names.emplace_back("UI_DEV_CREATE");
#endif
#ifdef __APPLE__
    names.insert(names.end(), {"AudioHardwareCreateProcessTap", "IOPMSleepSystem"});
    for (const RefusedMethod& refused : REFUSED_METHODS) names.push_back(nameOf(refused));
#endif
    return names;
}

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheDesktop)

} // namespace satellite::test

using satellite::test::refuse;
using satellite::test::refuseToBecome;

extern "C" {

int posix_spawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* /*file_actions*/,
                const posix_spawnattr_t* /*attrp*/, char* const argv[], char* const envp[]) {
    return satellite::test::startInstead(pid, path, argv, envp, "posix_spawn");
}

int posix_spawnp(pid_t* pid, const char* file, const posix_spawn_file_actions_t* /*file_actions*/,
                 const posix_spawnattr_t* /*attrp*/, char* const argv[], char* const envp[]) {
    return satellite::test::startInstead(pid, file, argv, envp, "posix_spawnp");
}

int execv(const char* path, char* const /*argv*/[]) { refuseToBecome(path, "execv"); }
int execvp(const char* file, char* const /*argv*/[]) { refuseToBecome(file, "execvp"); }
#ifdef __APPLE__ // whose header has another name for the first
int execve(const char* file, char* const /*argv*/[], char* const /*envp*/[]) {
    refuseToBecome(file, "execve");
}
#else
int execve(const char* path, char* const /*argv*/[], char* const /*envp*/[]) {
    refuseToBecome(path, "execve");
}
#endif
int execl(const char* path, const char* /*arg*/, ...) { refuseToBecome(path, "execl"); }
int execlp(const char* file, const char* /*arg*/, ...) { refuseToBecome(file, "execlp"); }

int kill(pid_t pid, int sig) {
    const bool onlyAsks = sig == 0;
    if (!onlyAsks && pid != getpid() && !satellite::test::isOwnProgram(pid)) {
        refuse("signal another program", "kill");
    }
    return satellite::test::realKill(pid, sig);
}

#ifdef __linux__
int ioctl(int fd, unsigned long request, ...) {
    if (request == UI_DEV_CREATE && !satellite::test::mayMakeDevices()) {
        refuse("make a controller, a mouse or a keyboard", "UI_DEV_CREATE");
    }
    va_list more;
    va_start(more, request);
    void* const argument = va_arg(more, void*); // one, of whatever type, as the system's reads it
    va_end(more);
    static auto* const real = satellite::test::systems(&::ioctl, "ioctl");
    return real(fd, request, argument);
}
#endif

#ifdef __APPLE__
// CoreGraphics', CoreAudio's and IOKit's, whose headers a test program does without.
void CGEventPost(uint32_t /*tap*/, void* /*event*/) {
    satellite::test::injected.fetch_add(1, std::memory_order_relaxed);
}
int AudioHardwareCreateProcessTap(void* /*description*/, uint32_t* /*tap*/) {
    refuse("listen to the Mac's sound", "AudioHardwareCreateProcessTap");
}
int IOPMSleepSystem(uint32_t /*port*/) { refuse("put the Mac to sleep", "IOPMSleepSystem"); }
#endif

} // extern "C"

#endif
