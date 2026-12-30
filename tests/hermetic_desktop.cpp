// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. What a test program does to the PC it runs on. On Windows it is taken at the
// program's own import table: input is counted and goes nowhere, names that every program on the PC
// sees become its own, and what no test may do ends the run and names the test. On Linux a desktop
// is reached through its session, which hermetic_account.cpp takes away. On macOS the window server
// is there for every program, and what a test could do to it, a monitor of its own, ends the run.
// scripts/check_architecture_laws.py holds this to what Satellite calls, and test_hermetic tries
// each act.
#include "before_static_objects.h"
#include "hermetic.h"
#include "test_watch.h"

#ifdef _WIN32

#include <winsock2.h>
#include <windows.h>

#include <cfgmgr32.h>
#include <hstring.h>
#include <mmdeviceapi.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace satellite::test {

namespace {

[[noreturn]] void refuse(const std::string& act, const char* call) {
    endRun(("a test must not " + act + " (" + call + ")").c_str());
}

std::atomic<uint64_t> injected{0};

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

template <size_t... WHICH> void refuseCalls(std::index_sequence<WHICH...> /*all*/) {
    (replaceImport(REFUSED[WHICH].module, REFUSED[WHICH].function, &refuseCall<WHICH>), ...);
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

uint64_t injectedInputs() noexcept { return injected.load(std::memory_order_relaxed); }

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

#elif defined(__APPLE__)

#include "test_env.h"

#include <dlfcn.h>
#include <objc/runtime.h>

namespace satellite::test {

namespace {

// Null in a program that has not loaded the library, which then has no desktop to reach either.
template <typename Function> Function* loaded(const char* name) {
    return reinterpret_cast<Function*>(dlsym(RTLD_DEFAULT, name));
}

id refuseMonitor(id /*self*/, SEL /*how*/, id /*descriptor*/) {
    endRun("a test must not add a monitor to this Mac (CGVirtualDisplay)");
}

// CI asks for a real one, on a runner whose desktop is nobody's.
void takeTheDesktop() {
    if (environmentValue("SATELLITE_TEST_REAL_DISPLAY")) return;
    auto* const lookUp = loaded<decltype(objc_lookUpClass)>("objc_lookUpClass");
    auto* const selector = loaded<decltype(sel_registerName)>("sel_registerName");
    auto* const replace = loaded<decltype(class_replaceMethod)>("class_replaceMethod");
    if (lookUp == nullptr || selector == nullptr || replace == nullptr) return;
    const Class monitor = lookUp("CGVirtualDisplay");
    if (monitor == nullptr) return;
    replace(monitor, selector("initWithDescriptor:"), reinterpret_cast<IMP>(&refuseMonitor),
            "@@:@");
}

} // namespace

std::vector<std::string> refusals() { return {"CGVirtualDisplay"}; }

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheDesktop)

} // namespace satellite::test

#else

std::vector<std::string> satellite::test::refusals() { return {}; }

#endif
