// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>

// A machine id is exactly 32 lowercase hex chars. Pulled out of the persisted-id
// load path so what counts as one is testable without the filesystem.
inline bool isValidMachineId(const std::string& id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// The id that `file` has, or a new one that is written there. Empty while it can neither be read
// nor kept: a dish goes by the address then, and would take any other id for another PC's.
std::string machineIdIn(const std::filesystem::path& file);

// Stable per-install identity as 32 lowercase hex chars, beside the config file, made by the first
// call that finds none there and cached once it is had; empty until then. Thread-safe. Lets the
// dish dedupe a remembered satellite by an id that outlives DHCP lease changes.
std::string ensureMachineId();
