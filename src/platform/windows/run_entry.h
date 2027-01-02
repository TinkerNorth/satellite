// SPDX-License-Identifier: LGPL-3.0-or-later
// The entry that starts Satellite with Windows, HKCU\...\Run "Satellite", below the functions of
// config.h. What may be done to it is core/autostart_policy.h's to say.
#pragma once

#include "core/autostart_policy.h"

#include <string>

namespace lifecycle {

// The quoting that the entry carries around its path. Installs before 1.0 wrote it without.
std::wstring stripQuotes(const std::wstring& entry);

// Whose `entry` is for the program `exe`. `isThere`: whether the program that it starts is.
satellite::EntryOwner ownerOfRunEntry(const std::wstring& entry, const std::wstring& exe,
                                      bool isThere);

} // namespace lifecycle
