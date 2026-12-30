// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. What a test program does to the PC it runs on. On Windows it is taken at the
// program's own import table: input is counted and goes nowhere, names that every program on the PC
// sees become its own, and what no test may do ends the run and names the test. On Linux a desktop
// is reached through its session, which hermetic_account.cpp takes away. On macOS the window server
// is there for every program, and what a test could do to it, a monitor of its own, ends the run.
#include "before_static_objects.h"
#include "hermetic.h"
#include "test_watch.h"

#ifdef _WIN32

#include <winsock2.h>
#include <windows.h>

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

namespace satellite::test {

namespace {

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

decltype(&::CreateMutexW) realCreateMutex = nullptr;

HANDLE WINAPI createOwnMutex(LPSECURITY_ATTRIBUTES security, BOOL owned, LPCWSTR name) {
    if (name == nullptr) return realCreateMutex(security, owned, nullptr);
    const std::wstring own =
        std::wstring(name) + L".test-" + std::to_wstring(GetCurrentProcessId());
    return realCreateMutex(security, owned, own.c_str());
}

decltype(&::CoCreateInstance) realCreateInstance = nullptr;

HRESULT WINAPI createNoSoundDevices(REFCLSID what, LPUNKNOWN outer, DWORD where, REFIID as,
                                    LPVOID* made) {
    if (IsEqualCLSID(what, __uuidof(MMDeviceEnumerator)) != 0) {
        endRun("a test must not touch the PC's sound devices; fake_sound_devices.h has others");
    }
    return realCreateInstance(what, outer, where, as, made);
}

struct Refused {
    const wchar_t* module;
    const char* function;
    const char* what;
};
constexpr std::array REFUSED = {
    Refused{L"user32.dll", "SetDisplayConfig", "change the monitors"},
    Refused{L"user32.dll", "ChangeDisplaySettingsExW", "change a monitor's mode"},
    Refused{L"user32.dll", "CreateSyntheticPointerDevice", "use a pen on the desktop"},
    Refused{L"shell32.dll", "ShellExecuteW", "open anything on the desktop"},
    Refused{L"shell32.dll", "ShellExecuteExW", "open anything on the desktop"},
    Refused{L"kernel32.dll", "CreateProcessW", "start a program"},
    Refused{L"advapi32.dll", "OpenSCManagerW", "ask for the PC's services"},
    Refused{L"powrprof.dll", "SetSuspendState", "put the PC to sleep"},
};

[[noreturn]] void refuse(const Refused& act) {
    const std::string why = std::string("a test must not ") + act.what + " (" + act.function + ")";
    endRun(why.c_str());
}

// On x64 the caller cleans up after a call, so one that takes nothing can stand in for any.
template <size_t WHICH> void refuseCall() { refuse(REFUSED[WHICH]); }

template <size_t... WHICH> void refuseCalls(std::index_sequence<WHICH...> /*all*/) {
    (replaceImport(REFUSED[WHICH].module, REFUSED[WHICH].function, &refuseCall<WHICH>), ...);
}

decltype(&::GetProcAddress) realFind = nullptr;

// Satellite finds some functions by name, so no import table has them.
FARPROC WINAPI findAllowed(HMODULE module, LPCSTR name) {
    for (const Refused& act : REFUSED) {
        if (!IS_INTRESOURCE(name) && std::strcmp(name, act.function) == 0) refuse(act);
    }
    return realFind(module, name);
}

void replaceImports() {
    replaceImport(L"user32.dll", "SendInput", &takeInput);
    replaceImport(L"user32.dll", "InjectTouchInput", &takeTouch);
    replaceImport(L"user32.dll", "RegisterHotKey", &keepHotKey);
    replaceImport(L"user32.dll", "UnregisterHotKey", &giveBackHotKey);
    realCreateMutex = replaceImport(L"kernel32.dll", "CreateMutexW", &createOwnMutex);
    realCreateInstance = replaceImport(L"ole32.dll", "CoCreateInstance", &createNoSoundDevices);
    refuseCalls(std::make_index_sequence<REFUSED.size()>{});
    realFind = replaceImport(L"kernel32.dll", "GetProcAddress", &findAllowed);
}
void takeTheDesktop() { orEndRun(&replaceImports); }

} // namespace

void* replaceImport(const wchar_t* module, const char* function, void* standIn) {
    static const auto find = &::GetProcAddress; // the system's: nothing stands in for it yet
    const HMODULE from = GetModuleHandleW(module);
    if (from == nullptr) return nullptr;
    void* const real = reinterpret_cast<void*>(find(from, function));
    if (real == nullptr) return nullptr;
    static std::map<void*, void*> standIns; // by what each stands in for
    void* const now = standIns.contains(real) ? standIns[real] : real;

    auto* const program = reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr));
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(program);
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(program + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& table =
        headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
    const std::span imports(reinterpret_cast<void**>(program + table.VirtualAddress),
                            table.Size / sizeof(void*));
    void* replaced = nullptr;
    for (void*& entry : imports) {
        if (entry != now) continue;
        auto* const page = static_cast<void*>(&entry);
        DWORD protection = 0;
        if (VirtualProtect(page, sizeof(entry), PAGE_READWRITE, &protection) == 0) {
            throw std::runtime_error(std::string("this program cannot stand in for ") + function);
        }
        entry = standIn;
        VirtualProtect(page, sizeof(entry), protection, &protection);
        standIns[real] = standIn;
        replaced = now;
    }
    return replaced;
}

uint64_t injectedInputs() noexcept { return injected.load(std::memory_order_relaxed); }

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

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheDesktop)

} // namespace satellite::test

#endif
