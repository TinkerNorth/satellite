// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/screen_sign.h"
#include "core/update_types.h"
#include "globals.h"

#include <string>
#include <vector>

namespace satellite::tray {

inline std::wstring toWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

inline std::wstring menuText(const std::string& text) { return toWide(menuLabel(text, '&')); }

// What a device shows or plays, a row each, optional physical-display restore, and the one item
// that ends viewing.
inline void appendScreenItems(HMENU menu, const std::vector<std::string>& rows,
                              const std::string& stopItem, const std::string& restoreItem = {}) {
    for (const std::string& row : rows) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, menuText(row).c_str());
    }
    if (!restoreItem.empty()) {
        AppendMenuW(menu, MF_STRING, IDM_RESTORE_DISPLAYS, menuText(restoreItem).c_str());
    }
    if (!stopItem.empty()) {
        AppendMenuW(menu, MF_STRING, IDM_STOP_SCREEN, menuText(stopItem).c_str());
    }
}

inline void appendScreenSwitch(HMENU menu, const std::string& label, bool works, bool on) {
    const UINT enabled = works ? MF_ENABLED : MF_GRAYED;
    const UINT checked = on ? MF_CHECKED : MF_UNCHECKED;
    AppendMenuW(menu, MF_STRING | enabled | checked, IDM_ALLOW_SCREEN, menuText(label).c_str());
}

struct UpdateMenuItem {
    UINT id = 0;
    UINT flags = 0;
    std::wstring label;
};

// The one update entry the tray menu shows, from the updater's state, so the
// label reflects what a click would do: a downloaded release installs, an
// available one downloads, a check or download in flight is shown greyed, and
// anything else offers a check.
inline UpdateMenuItem updateMenuItemFor(UpdateState state, bool available,
                                        const std::wstring& version) {
    if (state == UpdateState::Downloaded && available) {
        return {IDM_INSTALL_UPDATE, MF_STRING, L"Install Update " + version};
    }
    if (state == UpdateState::UpdateAvailable && available) {
        return {IDM_INSTALL_UPDATE, MF_STRING, L"Download Update " + version + L"..."};
    }
    if (state == UpdateState::Downloading || state == UpdateState::Verifying) {
        return {IDM_CHECK_UPDATES, MF_STRING | MF_GRAYED, L"Downloading update..."};
    }
    if (state == UpdateState::Checking) {
        return {IDM_CHECK_UPDATES, MF_STRING | MF_GRAYED, L"Checking for updates..."};
    }
    return {IDM_CHECK_UPDATES, MF_STRING, L"Check for Updates..."};
}

} // namespace satellite::tray
