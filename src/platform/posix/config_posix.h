// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <string>

std::string homeDir();
bool configDirOverride(std::string& dir);

// Creates `dir` and each missing parent 0700, the mode the XDG Base Directory
// specification gives a directory a program creates to write in. One that
// exists keeps its mode: "If the destination directory exists already the
// permissions should not be changed." False unless `dir` is a directory after.
bool makeOwnerDirs(const std::string& dir);
