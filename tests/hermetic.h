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

namespace satellite::test {

// The one folder that is the program's own, and gone when it ends. The rest are in it.
const std::filesystem::path& ownFolder();

// The calls that end the run for what they would do to the PC. test_hermetic_refusals tries each.
std::vector<std::string> refusals();

#ifdef _WIN32

// This program's own calls of a system function go to `standIn` from now on. Returns where they
// went until now, the system's own or an earlier stand-in; null when the program has none.
void* replaceImport(const wchar_t* module, const char* function, void* standIn);

template <typename Function>
Function replaceImport(const wchar_t* module, const char* function, Function standIn) {
    return reinterpret_cast<Function>(
        replaceImport(module, function, reinterpret_cast<void*>(standIn)));
}

// The mouse, key and touch events the program has injected so far. They went nowhere.
uint64_t injectedInputs() noexcept;

// Whether the program asked for this port for itself alone when it last bound it, or tried to.
// Every address is this PC's own here, so no second socket on another one can show it.
bool askedAlone(uint16_t port) noexcept;
#endif

} // namespace satellite::test
