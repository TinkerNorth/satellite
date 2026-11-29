// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdio>

namespace satellite::posix {

// Opens `path` for writing, truncated, and carrying exactly `mode` before the first byte is
// written: fopen would create it 0666 less the umask and keep an existing file's wider bits
// until a later chmod. A symlink in the file's place is refused rather than followed.
inline std::FILE* createFileForWrite(const char* path, mode_t mode) noexcept {
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) return nullptr;
    const bool narrowed = ::fchmod(fd, mode) == 0;
    std::FILE* f = narrowed ? ::fdopen(fd, "wb") : nullptr;
    if (f == nullptr) ::close(fd);
    return f;
}

} // namespace satellite::posix
