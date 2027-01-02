// SPDX-License-Identifier: LGPL-3.0-or-later
// A test program reaches nothing that belongs to the person who runs it. Before main,
// hermetic_account.cpp gives it a registry and folders of its own, hermetic_desktop.cpp keeps
// what it does to the mouse, the monitors and the sound devices from happening, and
// hermetic_network.cpp ends a run that talks to another machine. CMakeLists.txt links them into
// every program without being asked. A test that needs a stand-in more finds the means here.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace satellite::test {

// The one folder that is the program's own, and gone when it ends. The rest are in it.
const std::filesystem::path& ownFolder();

// Removes the own folders in `temp` of programs that are not running any more: one that is killed
// cannot do so itself. Every program does it at its start.
void clearAwayTheDead(const std::filesystem::path& temp);

// The calls that end the run for what they would do to the PC. test_hermetic_refusals tries each.
std::vector<std::string> refusals();

// Whether whoever runs the program wants real devices on this PC, such as a monitor or a
// controller: SATELLITE_TEST_REAL_DEVICES. CI does, on a runner that is nobody's, for the tests
// that need them.
bool mayMakeDevices();

// The mouse, key and touch events the program has injected so far. They went nowhere.
uint64_t injectedInputs() noexcept;

// The next call that sends a datagram, or a batch of them, gets this error of the system's instead.
void refuseNextSend(int error) noexcept;

#ifdef _WIN32

// This program's own calls of a system function go to `standIn` from now on. Returns where they
// went until now, the system's own or an earlier stand-in; null when the program has none.
void* replaceImport(const wchar_t* module, const char* function, void* standIn);

template <typename Function>
Function replaceImport(const wchar_t* module, const char* function, Function standIn) {
    return reinterpret_cast<Function>(
        replaceImport(module, function, reinterpret_cast<void*>(standIn)));
}

// Whether the program asked for this port for itself alone when it last bound it, or tried to.
// Every address is this PC's own here, so no second socket on another one can show it.
bool askedAlone(uint16_t port) noexcept;

#else

// The system's own function of this name, for a stand-in to hand on to, and for a test that means
// it: to start a program that is its own.
template <typename Function> Function* systems(Function* /*itsType*/, const char* name) {
    return reinterpret_cast<Function*>(dlsym(RTLD_NEXT, name));
}

// While one lives, no program ends the run that Satellite would start: it is written down, with its
// arguments, and `instead` runs in its place.
class StartedPrograms {
  public:
    StartedPrograms();
    ~StartedPrograms();
    StartedPrograms(const StartedPrograms&) = delete;
    StartedPrograms& operator=(const StartedPrograms&) = delete;

    std::vector<std::string> lines;
    std::string instead = "true";
};

#endif

} // namespace satellite::test
