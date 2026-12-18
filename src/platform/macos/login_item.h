// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

namespace satellite::macos {

// True when the running process lives inside a code-signed .app bundle on
// macOS 13+ where SMAppService.mainApp is supported. Bare binaries, unsigned
// dev bundles, and hermetic tests return false and use the LaunchAgent plist.
bool canUseMainAppLoginItem();

// Register or unregister via SMAppService.mainApp. Returns true if
// SMAppService handled the transition; false signals the caller to fall back
// to the LaunchAgent plist.
bool setMainAppLoginItem(bool enable);

// Read SMAppService.mainApp status into `outEnabled`. Returns true when
// SMAppService answered; false signals the caller to fall back to the
// LaunchAgent plist.
bool getMainAppLoginItem(bool& outEnabled);

} // namespace satellite::macos
