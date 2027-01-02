// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/own_files.h"

#include "net/atomic_file.h"

#include <array>
#include <cstdint>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace satellite {

namespace {

namespace fs = std::filesystem;

constexpr uint64_t MAX_OWN_FILE_BYTES = 16ULL * 1024ULL * 1024ULL;

// Nobody has to be kept from making two contents of one digest: who can write the file needs none.
size_t digestOf(const SecretText& bytes) { return std::hash<std::string_view>{}(bytes.view()); }

bool isNoEntry(const fs::path& path) {
    std::error_code ignored;
    return fs::symlink_status(path, ignored).type() == fs::file_type::not_found;
}

// Absent, Read or Unreadable. In a folder that cannot be looked into nothing is known to be absent,
// a name without a folder is a file of whoever owns the current one, and symbolic links, pipes,
// directories and oversized files are never followed or read.
FileState readOne(const fs::path& path, SecretText& bytes) {
    bytes.clear();
    if (!path.is_absolute()) return FileState::Unreadable;
#ifdef _WIN32
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            std::error_code ignored;
            return fs::is_directory(path.parent_path(), ignored) ? FileState::Absent
                                                                 : FileState::Unreadable;
        }
        return FileState::Unreadable;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool hasInfo =
        GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &info) != FALSE;
    const uint64_t fileSize =
        hasInfo ? (static_cast<uint64_t>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow : 0ULL;
    const DWORD forbidden = DWORD{FILE_ATTRIBUTE_DIRECTORY} | DWORD{FILE_ATTRIBUTE_REPARSE_POINT};
    const bool isRegular = hasInfo && (info.dwFileAttributes & forbidden) == 0U;
    if (!isRegular || fileSize > MAX_OWN_FILE_BYTES) {
        CloseHandle(h);
        return FileState::Unreadable;
    }
    SecretText out;
    out.reserve(static_cast<size_t>(fileSize));
    SecretArray<8192> chunk{};
    for (;;) {
        DWORD got = 0;
        if (ReadFile(h, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr) == FALSE) {
            CloseHandle(h);
            return FileState::Unreadable;
        }
        if (got == 0U) break;
        if (got > MAX_OWN_FILE_BYTES - out.size()) {
            CloseHandle(h);
            return FileState::Unreadable;
        }
        out.append(reinterpret_cast<const char*>(chunk.data()), got);
    }
    CloseHandle(h);
    bytes = std::move(out);
    return FileState::Read;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            std::error_code ignored;
            return fs::is_directory(path.parent_path(), ignored) ? FileState::Absent
                                                                 : FileState::Unreadable;
        }
        return FileState::Unreadable;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > MAX_OWN_FILE_BYTES) {
        ::close(fd);
        return FileState::Unreadable;
    }
    SecretText out;
    out.reserve(static_cast<size_t>(st.st_size));
    SecretArray<8192> chunk{};
    for (;;) {
        const ssize_t got = ::read(fd, chunk.data(), chunk.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return FileState::Unreadable;
        }
        if (got == 0) break;
        const auto count = static_cast<size_t>(got);
        if (count > MAX_OWN_FILE_BYTES - out.size()) {
            ::close(fd);
            return FileState::Unreadable;
        }
        out.append(reinterpret_cast<const char*>(chunk.data()), count);
    }
    ::close(fd);
    bytes = std::move(out);
    return FileState::Read;
#endif
}

FileState readAll(const std::vector<fs::path>& paths, const OwnFiles::IsWhole& isWhole,
                  OwnFiles::Contents& contents) {
    contents.assign(paths.size(), {});
    size_t absent = 0;
    for (size_t i = 0; i < paths.size(); ++i) {
        const FileState one = readOne(paths[i], contents[i]);
        if (one == FileState::Unreadable) return one;
        if (one == FileState::Absent) ++absent;
    }
    if (absent == paths.size()) return FileState::Absent;
    return absent == 0 && isWhole(contents) ? FileState::Read : FileState::Damaged;
}

// The first such name that nothing has, so that an older one stays too.
fs::path nameAside(const fs::path& path) {
    constexpr int NAMES = 1000;
    fs::path aside;
    for (int n = 1; n <= NAMES; ++n) {
        aside = path;
        aside += ".damaged-" + std::to_string(n);
        if (isNoEntry(aside)) return aside;
    }
    return {};
}

bool setAside(const std::vector<fs::path>& paths, fs::path& firstName) {
    for (const fs::path& path : paths) {
        if (isNoEntry(path)) continue;
        const fs::path aside = nameAside(path);
        std::error_code error;
        if (!aside.empty()) fs::rename(path, aside, error);
        if (aside.empty() || error) return false;
        if (firstName.empty()) firstName = aside;
    }
    return true;
}

} // namespace

OwnFiles::OwnFiles(std::vector<OwnFile> files, Keeps keeps) {
    for (OwnFile& file : files) {
        if (keeps == Keeps::ACopy) {
            copies_.push_back(file.path);
            copies_.back() += ".bak";
        }
        files_.push_back(std::move(file.path));
        isSecret_.push_back(file.isSecret);
    }
    left_.resize(files_.size());
}

OwnFiles::Found OwnFiles::read(const IsWhole& isWhole) {
    Found found;
    Contents copy;
    found.file = readAll(files_, isWhole, found.contents);
    FileState copyState = copies_.empty() ? FileState::Absent : readAll(copies_, isWhole, copy);
    if (found.file == FileState::Unreadable && copyState == FileState::Read &&
        !areCopiesUpToDate()) {
        copyState = FileState::Unreadable;
    }
    const AfterReading next = afterReading(found.file, copyState);
    found.from = next.from;
    isSettled_ = next.mayWrite && (!next.setFileAside || setAside(files_, found.keptAs)) &&
                 (!next.setCopyAside || setAside(copies_, found.keptAs));
    left_.assign(files_.size(), std::nullopt);
    switch (next.from) {
    case StartFrom::File:
        for (size_t i = 0; i < files_.size(); ++i) left_[i] = digestOf(found.contents[i]);
        if (!copies_.empty() && copyState != FileState::Unreadable && copy != found.contents) {
            replace(copies_, found.contents);
        }
        break;
    case StartFrom::Copy:
        found.contents = std::move(copy);
        save(found.contents);
        break;
    case StartFrom::Nothing:
        found.contents.clear();
        break;
    }
    return found;
}

bool OwnFiles::save(const Contents& contents) {
    if (!isSettled_ || contents.size() != files_.size() || !isWhatWasLeft()) return false;
    size_t written = 0;
    for (; written < files_.size(); ++written) {
        if (!atomicWriteFilePath(files_[written], contents[written].view(), isSecret_[written])) {
            break;
        }
    }
    if (written < files_.size()) {
        for (size_t i = 0; i < written; ++i) {
            if (!left_[i].has_value()) {
                std::error_code error;
                fs::remove(files_[i], error);
                if (error) isSettled_ = false;
            } else {
                isSettled_ = false;
            }
        }
        return false;
    }
    for (size_t i = 0; i < files_.size(); ++i) left_[i] = digestOf(contents[i]);
    if (!copies_.empty()) replace(copies_, contents);
    return true;
}

// Not where somebody has written a file who makes no copy, as older versions do. What was switched
// off or taken away since would come back.
bool OwnFiles::areCopiesUpToDate() const {
    for (size_t i = 0; i < files_.size(); ++i) {
        std::error_code error;
        const fs::file_time_type file = fs::last_write_time(files_[i], error);
        if (error || fs::last_write_time(copies_[i], error) < file || error) return false;
    }
    return true;
}

bool OwnFiles::isWhatWasLeft() {
    SecretText bytes;
    for (size_t i = 0; i < files_.size(); ++i) {
        const FileState now = readOne(files_[i], bytes);
        if (now == FileState::Unreadable) return false;
        const bool isSame =
            now == FileState::Absent ? !left_[i].has_value() : left_[i] == digestOf(bytes);
        if (isSame) continue;
        isSettled_ = false;
        return false;
    }
    return true;
}

bool OwnFiles::replace(const std::vector<fs::path>& paths, const Contents& contents) const {
    if (contents.size() != paths.size() || paths.size() > isSecret_.size()) return false;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!atomicWriteFilePath(paths[i], contents[i].view(), isSecret_[i])) return false;
    }
    return true;
}

} // namespace satellite
