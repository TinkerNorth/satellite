// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/atomic_file.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace satellite {

bool atomicWriteFilePath(const std::filesystem::path& path, std::string_view bytes,
                         bool ownerOnly) {
    if (path.empty()) return false;
#ifdef _WIN32
    (void)ownerOnly;
    std::filesystem::path tmp = path;
    tmp += L".tmp";

    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    bool ok = true;
    size_t off = 0;
    while (off < bytes.size()) {
        const size_t rem = bytes.size() - off;
        const DWORD chunk = rem > 0x10000000U ? 0x10000000U : static_cast<DWORD>(rem);
        DWORD wrote = 0;
        if (WriteFile(h, bytes.data() + off, chunk, &wrote, nullptr) == 0 || wrote == 0) {
            ok = false;
            break;
        }
        off += wrote;
    }
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok || MoveFileExW(tmp.c_str(), path.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
#else
    const std::string targetPath = path.string();
    if (targetPath.find("..") != std::string::npos) return false;
    const std::string tmpPath = targetPath + ".tmp";
    if (tmpPath.find("..") != std::string::npos) return false;
    const mode_t mode = ownerOnly ? 0600 : 0644;
    const int fd =
        ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) return false;
    if (::fchmod(fd, mode) != 0) {
        ::close(fd);
        ::unlink(tmpPath.c_str());
        return false;
    }

    bool ok = true;
    size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;
    if (!ok || ::rename(tmpPath.c_str(), targetPath.c_str()) != 0) {
        ::unlink(tmpPath.c_str());
        return false;
    }

    const std::string parentPath = path.parent_path().string();
    if (!parentPath.empty() && parentPath.find("..") == std::string::npos) {
        const int dirFd = ::open(parentPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirFd >= 0) {
            (void)::fsync(dirFd);
            ::close(dirFd);
        }
    }
    return true;
#endif
}

} // namespace satellite
