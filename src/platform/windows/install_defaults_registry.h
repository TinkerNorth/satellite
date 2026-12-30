// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/install_defaults.h"
#include "platform/windows/win_registry.h"
#include "platform/windows/win_utf8.h"

namespace installdefaults {

inline const wchar_t* const kRegistrySubkey = L"SOFTWARE\\TinkerNorth\\Satellite\\InstallDefaults";

inline satellite::InstallDefaults readInstallDefaults(HKEY root, const wchar_t* subkey) {
    using satellite::win::registryDword;
    satellite::InstallDefaults d;
    d.stamp = satellite::win::wideToUtf8(satellite::win::registryString(root, subkey, L"Stamp"));
    d.autoCheck = registryDword(root, subkey, L"AutoCheckUpdates").value_or(d.autoCheck) != 0;
    d.crashReporting = registryDword(root, subkey, L"CrashReports").value_or(d.crashReporting) != 0;
    return d;
}

inline satellite::InstallDefaults readInstallDefaults() {
    return readInstallDefaults(HKEY_LOCAL_MACHINE, kRegistrySubkey);
}

} // namespace installdefaults
