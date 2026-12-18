// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>

namespace satellite::linuxos {

// Quotes an executable path for a Freedesktop Desktop Entry Exec= line.
// Inside double quotes, `"`, `` ` ``, `$`, and `\` must be backslash-escaped,
// and literal `%` doubled as `%%` so it is not read as a field code.
inline std::string escapeDesktopExecArg(std::string_view path) {
    std::string out;
    out.reserve(path.size() + 4);
    out.push_back('"');
    for (const char ch : path) {
        if (ch == '"' || ch == '`' || ch == '$' || ch == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (ch == '%') {
            out += "%%";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}

// Prefers $APPIMAGE when set (an AppImage's /proc/self/exe lives inside a
// transient /tmp/.mount_* FUSE mount that vanishes on reboot) and quotes the
// resulting Exec= value so spaced paths survive autostart.
inline std::string resolveAutostartExec(const char* appImageEnv, std::string_view fallbackExe) {
    const bool hasAppImage = appImageEnv != nullptr && appImageEnv[0] != '\0';
    return escapeDesktopExecArg(hasAppImage ? std::string_view(appImageEnv) : fallbackExe);
}

} // namespace satellite::linuxos
