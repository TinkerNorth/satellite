// SPDX-License-Identifier: LGPL-3.0-or-later
// The entry that starts Satellite with Windows, HKCU\...\Run "Satellite". setAutoStart and
// getAutoStart (config.h) are on top of it, and what sets it right at every start.
#pragma once

#include <string>

namespace lifecycle {

// The quoting that the entry carries around its path. Installs before 1.0 wrote it without.
std::wstring stripQuotes(const std::wstring& entry);

// Whether the entry is (re)written for `exe`. Never for an entry pointing
// at a DIFFERENT real exe, which lets a side-loaded build coexist with an
// installed one; yes when there is none, when it already points at this exe
// (re-normalising quoting and case), or when its target is gone (self-heal).
bool runEntryNeedsWrite(const std::wstring& entry, const std::wstring& exe, bool targetExists);

// Idempotent self-heal of the entry where the settings want one, in case the installer wrote to
// the wrong user's hive or the exe moved. Never deletes: the user's switch does that.
void reconcileAutoStart(bool isWanted);

} // namespace lifecycle
