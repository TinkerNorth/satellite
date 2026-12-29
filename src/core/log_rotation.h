// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace satellite {

inline void purgeOldLogs(const std::filesystem::path& dir, std::chrono::hours retention) {
    if (dir.empty()) return;
    const auto cutoff = std::filesystem::file_time_type::clock::now() - retention;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        if (it->path().extension() != ".log" || !it->is_regular_file(entryEc)) continue;
        const auto written = it->last_write_time(entryEc);
        if (!entryEc && written < cutoff) std::filesystem::remove(it->path(), entryEc);
    }
}

// Moves `current` (e.g. satellite-20260101.log) to the first unused numbered
// sibling `.1.log` .. `.(maxSuffix-1).log`, never overwriting earlier rotated
// files unless every slot is already occupied.
inline bool rotateLogFile(const std::filesystem::path& current, int maxSuffix = 100) {
    if (current.empty() || maxSuffix <= 1) return false;
    const std::filesystem::path parent = current.parent_path();
    const std::filesystem::path stem = current.stem();
    const std::filesystem::path ext = current.extension();
    for (int n = 1; n < maxSuffix; ++n) {
        std::filesystem::path candidate = stem;
        candidate += "." + std::to_string(n);
        candidate += ext;
        const std::filesystem::path rotated = parent.empty() ? candidate : (parent / candidate);
        std::error_code existsEc;
        const bool taken = std::filesystem::exists(rotated, existsEc);
        if (!existsEc && taken && n + 1 < maxSuffix) continue;
        std::error_code renameEc;
        std::filesystem::rename(current, rotated, renameEc);
        if (!renameEc) return true;
    }
    return false;
}

} // namespace satellite
