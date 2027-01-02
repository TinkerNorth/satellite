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

// The text inside a single double-quoted argument, with backslashes before its letters removed.
// Empty where `token` is not one quoted argument from start to end.
inline std::string singleQuoted(std::string_view token) {
    if (token.size() < 2U || token.front() != '"' || token.back() != '"') return {};
    std::string out;
    out.reserve(token.size() - 2U);
    bool isAfterBackslash = false;
    for (const char c : token.substr(1U, token.size() - 2U)) {
        if (isAfterBackslash) {
            out += c;
            isAfterBackslash = false;
        } else if (c == '\\') {
            isAfterBackslash = true;
        } else if (c == '"') {
            return {};
        } else {
            out += c;
        }
    }
    return isAfterBackslash ? std::string() : out;
}

// The single quoted argument after the wrapper Satellite writes, or empty for any other command.
inline std::string_view argumentAfterOwnPrefix(std::string_view command,
                                               std::string_view shPrefix) {
    if (command.starts_with('"')) return command;
    constexpr std::string_view ENV_PREFIX = "/usr/bin/env ";
    if (command.starts_with(ENV_PREFIX)) return command.substr(ENV_PREFIX.size());
    if (command.starts_with(shPrefix)) return command.substr(shPrefix.size());
    return {};
}

inline std::string withOneOfTwo(std::string text, char c) {
    for (size_t at = text.find(c); at != std::string::npos; at = text.find(c, at + 1)) {
        if (at + 1 < text.size() && text[at + 1] == c) text.erase(at, 1);
    }
    return text;
}

// The program that `value` starts, as desktopExec or an earlier version has written it. Empty for
// any other command.
inline std::string programOfDesktopExec(std::string_view value) {
    const std::string shPrefix = "/bin/sh -c " + desktopArgument("exec \"$0\"") + ' ';
    const std::string_view arg = argumentAfterOwnPrefix(value, shPrefix);
    if (arg.empty()) return {};
    return withOneOfTwo(singleQuoted(withOneOfTwo(std::string(arg), '\\')), '%');
}

// The same for systemdExec.
inline std::string programOfSystemdExec(std::string_view value) {
    const std::string shPrefix = "/bin/sh -c " + systemdArgument("exec \"$0\"") + ' ';
    const std::string_view arg = argumentAfterOwnPrefix(value, shPrefix);
    if (arg.empty()) return {};
    const std::string program = withOneOfTwo(singleQuoted(arg), '%');
    return value.starts_with('"') ? program : withOneOfTwo(program, '$');
}

} // namespace satellite::linuxos
