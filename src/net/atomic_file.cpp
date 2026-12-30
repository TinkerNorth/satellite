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
#include <cstring>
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
    const std::string baseName = path.filename().string();
    if (baseName.empty() || baseName == "." || std::strstr(baseName.c_str(), "..") != nullptr ||
        std::strchr(baseName.c_str(), '/') != nullptr ||
        std::strchr(baseName.c_str(), '\\') != nullptr) {
        return false;
    }

    int dirFd = -1;
    const std::filesystem::path parent = path.parent_path();
    if (parent.empty()) {
        dirFd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } else {
        const std::filesystem::path normDir = parent.lexically_normal();
        for (const auto& part : normDir) {
            if (part == "..") return false;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(normDir, ec)) return false;
        dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    if (dirFd < 0) return false;

    const std::string tmpName = baseName + ".tmp";
    if (std::strstr(tmpName.c_str(), "..") != nullptr ||
        std::strchr(tmpName.c_str(), '/') != nullptr ||
        std::strchr(tmpName.c_str(), '\\') != nullptr) {
        ::close(dirFd);
        return false;
    }

    const mode_t mode = ownerOnly ? 0600 : 0644;
    const int fd = ::openat(dirFd, tmpName.c_str(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) {
        ::close(dirFd);
        return false;
    }
    if (::fchmod(fd, mode) != 0) {
        ::close(fd);
        (void)::unlinkat(dirFd, tmpName.c_str(), 0);
        ::close(dirFd);
        return false;
    }

    bool ok = true;
    size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;
    if (!ok || ::renameat(dirFd, tmpName.c_str(), dirFd, baseName.c_str()) != 0) {
        (void)::unlinkat(dirFd, tmpName.c_str(), 0);
        ::close(dirFd);
        return false;
    }

    (void)::fsync(dirFd);
    ::close(dirFd);
    return true;
#endif
}

} // namespace satellite
