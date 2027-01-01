// SPDX-License-Identifier: LGPL-3.0-or-later
// The line that starts Satellite, in the two files that do so at login: Exec= of a desktop entry
// and ExecStart= of a systemd unit. Each has rules of its own, and a path may have any letter.
#pragma once

#include <string>
#include <string_view>

namespace satellite::linuxos {

// Prefers $APPIMAGE when set (an AppImage's /proc/self/exe lives inside a
// transient /tmp/.mount_* FUSE mount that vanishes on reboot).
inline std::string autostartProgram(const char* appImageEnv, std::string_view fallbackExe) {
    const bool hasAppImage = appImageEnv != nullptr && appImageEnv[0] != '\0';
    return std::string(hasAppImage ? std::string_view(appImageEnv) : fallbackExe);
}

// Desktop Entry Specification, "The Exec key": an argument in double quotes, in which `"`, `` ` ``,
// `$` and `\` have a backslash before them, and "%%" is a "%". The value is a string, and there a
// backslash is written as two.
inline std::string desktopArgument(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '`' || c == '$') out += "\\\\";
        if (c == '\\') out += "\\\\\\";
        if (c == '%') out += '%';
        out += c;
    }
    return out + '"';
}

// systemd.service(5), "Command lines", and systemd.unit(5), "Specifiers".
inline std::string systemdArgument(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '$' || c == '%') out += c;
        out += c;
    }
    return out + '"';
}

// Of the program itself a reader takes fewer letters than of an argument: GLib looks for it before
// it reads "%%" as "%", and systemd, which starts some desktops' entries too, refuses one with a
// quote or a backslash in its name, however that is written. Another program starts such a one.
// That is env, which would take a name with "=" in it for a variable, and a shell for those.
inline std::string startedByAnother(std::string_view program,
                                    std::string (*argument)(std::string_view)) {
    if (program.find('=') == std::string_view::npos) return "/usr/bin/env " + argument(program);
    return "/bin/sh -c " + argument("exec \"$0\"") + ' ' + argument(program);
}

inline std::string desktopExec(std::string_view program) {
    const bool isPlain = program.find_first_of("\"'\\`$%") == std::string_view::npos;
    return isPlain ? '"' + std::string(program) + '"' : startedByAnother(program, &desktopArgument);
}

// A unit's own program may have a "$", which is no variable there.
inline std::string systemdExec(std::string_view program) {
    if (program.find_first_of("\"'\\") != std::string_view::npos) {
        return startedByAnother(program, &systemdArgument);
    }
    std::string out = "\"";
    for (const char c : program) {
        if (c == '%') out += '%';
        out += c;
    }
    return out + '"';
}

} // namespace satellite::linuxos
