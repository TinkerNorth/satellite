// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure lookup and path-validation rules for locating Intel's oneVPL / Media SDK
// hardware runtime DLL from the graphics driver's Windows DriverStore registration
// without searching PATH, the working directory, or user environment variables.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace satellite::screen {

struct IntelPnpDevice {
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    bool operator==(const IntelPnpDevice&) const = default;
};

std::optional<IntelPnpDevice> parseIntelDeviceInstanceId(std::string_view instanceId);
bool isTrustedIntelDriverDir(std::string_view dir, std::string_view systemRoot);
std::optional<std::string> selectIntelRuntimeDll(std::span<const std::string> filenames);
std::string joinWindowsPath(std::string_view dir, std::string_view file);

} // namespace satellite::screen
