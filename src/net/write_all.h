// SPDX-License-Identifier: LGPL-3.0-or-later
// POSIX only: Windows' WriteFile takes a disk file's bytes in one call.
#pragma once

#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <string_view>

namespace satellite {

// All of `bytes`, in as many calls as that takes. False when the system refuses, with its reason in
// errno, or takes nothing, which is no progress and names no reason: EIO then.
inline bool writeAll(int fd, std::string_view bytes) noexcept {
    while (!bytes.empty()) {
        const ssize_t taken = ::write(fd, bytes.data(), bytes.size());
        if (taken < 0 && errno == EINTR) continue;
        if (taken == 0) errno = EIO;
        if (taken <= 0) return false;
        bytes.remove_prefix(static_cast<size_t>(taken));
    }
    return true;
}

} // namespace satellite
