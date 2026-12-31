// SPDX-License-Identifier: LGPL-3.0-or-later
// A folder of the test's own for the settings, and for what lies beside them.
#pragma once

#include "hermetic.h"
#include "test_util.h"

#include <filesystem>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace satellite::test {

// configPath() is in `folder` from now on.
inline void keepSettingsIn(const std::filesystem::path& folder) {
#ifdef _WIN32
    SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", folder.c_str());
#else
    setenv("SATELLITE_CONFIG_DIR", folder.c_str(), 1);
#endif
}

// Another one each time, empty, and with letters that a code page lacks.
inline std::filesystem::path newSettingsFolder() {
    static int count = 0;
    const std::filesystem::path folder = ownFolder() / std::to_string(++count) / foreignName();
    std::filesystem::create_directories(folder);
    keepSettingsIn(folder);
    return folder;
}

} // namespace satellite::test
