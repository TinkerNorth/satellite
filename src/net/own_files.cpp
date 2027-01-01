// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/own_files.h"

#include "core/file_util.h"
#include "net/atomic_file.h"

#include <string_view>
#include <system_error>
#include <utility>

namespace satellite {

namespace {

namespace fs = std::filesystem;

// Nobody has to be kept from making two contents of one digest: who can write the file needs none.
size_t digestOf(const std::string& bytes) { return std::hash<std::string_view>{}(bytes); }

bool isNoEntry(const fs::path& path) {
    std::error_code ignored;
    return fs::symlink_status(path, ignored).type() == fs::file_type::not_found;
}

// Absent, Read or Unreadable. In a folder that cannot be looked into nothing is known to be absent,
// and a name without a folder is a file of whoever owns the current one.
FileState readOne(const fs::path& path, std::string& bytes) {
    if (!path.is_absolute()) return FileState::Unreadable;
    std::error_code ignored;
    if (isNoEntry(path)) {
        const bool isKnown = fs::is_directory(path.parent_path(), ignored);
        return isKnown ? FileState::Absent : FileState::Unreadable;
    }
    // What is no file, such as a pipe, may never come to an end.
    const bool isFile = fs::is_regular_file(path, ignored);
    return isFile && readFileBytes(path, bytes) ? FileState::Read : FileState::Unreadable;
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
        if (copyState != FileState::Unreadable && copy != found.contents) {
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
    if (!isSettled_ || !isWhatWasLeft()) return false;
    if (!replace(files_, contents)) return false;
    for (size_t i = 0; i < files_.size(); ++i) left_[i] = digestOf(contents[i]);
    replace(copies_, contents);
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
    std::string bytes;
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
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!atomicWriteFilePath(paths[i], contents[i], isSecret_[i])) return false;
    }
    return true;
}

} // namespace satellite
