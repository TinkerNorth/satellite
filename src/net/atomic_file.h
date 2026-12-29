// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string_view>

namespace satellite {

// Writes `bytes` to `path` via a sibling `.tmp` file with fsync/FlushFileBuffers
// and atomic rename. On POSIX: O_NOFOLLOW | O_CLOEXEC, fchmod(0600 or 0644),
// EINTR-safe writes, file + best-effort parent-directory fsync.
bool atomicWriteFilePath(const std::filesystem::path& path, std::string_view bytes,
                         bool ownerOnly = true);

} // namespace satellite
