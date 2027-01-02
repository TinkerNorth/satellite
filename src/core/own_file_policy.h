// SPDX-License-Identifier: LGPL-3.0-or-later
// What follows when Satellite has read one of its own files, such as the settings, and the copy
// that lies beside it. net/own_files.h reads and replaces them.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace satellite {

// What became of reading a file.
enum class FileState : uint8_t {
    Absent,     // there is none
    Read,       // all of it was had, and it is what it should be
    Damaged,    // all of it was had, and it is not
    Unreadable, // it could not be had, or nobody can say whether there is one
};

enum class StartFrom : uint8_t { File, Copy, Nothing };

struct AfterReading {
    StartFrom from = StartFrom::Nothing;
    // Never over a file that nobody has read, nor while the copy may still have what the file lost.
    bool mayWrite = false;
    // The damaged one is kept under another name before that.
    bool setFileAside = false;
    bool setCopyAside = false;

    bool operator==(const AfterReading&) const = default;
};

constexpr AfterReading afterReading(FileState file, FileState copy) noexcept {
    const StartFrom copyIfGood = copy == FileState::Read ? StartFrom::Copy : StartFrom::Nothing;
    switch (file) {
    case FileState::Read:
        return {StartFrom::File, true, false, false};
    case FileState::Unreadable:
        return {copyIfGood, false, false, false};
    case FileState::Absent:
    case FileState::Damaged:
        break;
    }
    if (copy == FileState::Unreadable) return {};
    return {copyIfGood, true, file == FileState::Damaged, copy == FileState::Damaged};
}

// A virus scanner or a backup lets go of a file within a moment: whoever waits for it asks so often
// at once, so far apart.
inline constexpr int TRIES_AT_ONCE = 5;
inline constexpr std::chrono::milliseconds BETWEEN_TRIES{50};

// How long to leave a file alone that could not be had so many times in a row, by whoever can go on
// without it: a moment first, then less and less often.
constexpr std::chrono::milliseconds retryDelayAfter(uint32_t failures) noexcept {
    constexpr std::chrono::milliseconds FIRST{250};
    constexpr std::chrono::milliseconds LAST{30000};
    std::chrono::milliseconds delay = FIRST;
    for (uint32_t n = 1; n < failures && delay < LAST; ++n) delay *= 2;
    return std::min(delay, LAST);
}

} // namespace satellite
