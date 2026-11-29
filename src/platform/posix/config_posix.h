// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

std::string homeDir();
bool configDirOverride(std::string& dir);

// Creates `dir` and each missing parent 0700, the mode the XDG Base Directory
// specification gives a directory a program creates to write in. One that
// exists keeps its mode: "If the destination directory exists already the
// permissions should not be changed." False unless `dir` is a directory after.
bool makeOwnerDirs(const std::string& dir);

// What became of one secret-bearing file at start-up.
enum class PrivateFileState : uint8_t {
    Absent,    // nothing there
    Private,   // already owner-only, left untouched
    Narrowed,  // group or other bits were set; now owner-only
    NotAFile,  // a symlink or anything but a regular file: not followed, not changed
    StillOpen, // could not be opened, read or narrowed; others may still read it
};

struct PrivateFileReport {
    std::string path;
    PrivateFileState state = PrivateFileState::Absent;
    unsigned modeBefore = 0; // permission bits found, where the file could be read
    int error = 0;           // errno, for StillOpen
};

// Narrows every secret-bearing file Satellite keeps in `configDir` (config.json
// and a leftover config.json.tmp, which hold the pairing keys; the TLS private
// key; the keystore's keyfile) to owner-only when a group or other bit is set.
// Each file is opened without following a link and changed through that
// descriptor. Releases before 2.4.0 wrote config.json 0644 less the umask, and
// a save is the only other thing that narrows it, so this runs at every start.
std::vector<PrivateFileReport> narrowPrivateFiles(const std::string& configDir);

// The directory configPath() names a file in.
std::string configDir();

// The log line for a report, empty for Absent and Private.
std::string privateFileLogLine(const PrivateFileReport& report);
