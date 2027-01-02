// SPDX-License-Identifier: LGPL-3.0-or-later
// Satellite's own files: what it has to find again at the next start. They are read and replaced
// here alone (law A7), and what has not been read is never written over, moved or deleted.
#pragma once

#include "core/own_file_policy.h"
#include "core/secret.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace satellite {

struct OwnFile {
    std::filesystem::path path;
    bool isSecret = true; // its owner's alone, where a file has modes
};

enum class Keeps : uint8_t {
    ACopy,  // beside each file, under its name and ".bak", with what the file has
    NoCopy, // for what is of no use once it is damaged
};

// One file, or several that mean something only together, as a certificate and its key do.
// One thread at a time.
class OwnFiles {
  public:
    using Contents = std::vector<SecretText>; // in the order of the files (self-wiping)
    using IsWhole = std::function<bool(const Contents&)>;

    explicit OwnFiles(std::vector<OwnFile> files, Keeps keeps = Keeps::ACopy);

    struct Found {
        StartFrom from = StartFrom::Nothing;
        FileState file = FileState::Absent; // what became of the files themselves
        Contents contents;                  // none where there is nothing to start from
        std::filesystem::path keptAs;       // the first damaged file's name from now on
    };
    // `isWhole` says whether contents are what the files should have. What is damaged is set aside,
    // and what is missing beside it is written again: a file from its copy, a copy from its file.
    // For a file that cannot be read its copy stands in, but not one that is older than the file.
    Found read(const IsWhole& isWhole);

    // Whether save() may be called. Not before read(), nor after one that could not read what is
    // there, nor once somebody else has written the files: then they have to be read first.
    bool isSettled() const noexcept { return isSettled_; }

    // False, and the files are as they were, where they may not be written or cannot be.
    bool save(const Contents& contents);

  private:
    bool areCopiesUpToDate() const;
    bool isWhatWasLeft();
    bool replace(const std::vector<std::filesystem::path>& paths, const Contents& contents) const;

    std::vector<std::filesystem::path> files_;
    std::vector<std::filesystem::path> copies_; // none where none is kept
    std::vector<bool> isSecret_;
    // The digest of what each file had when it was last read or written here; nothing: no file.
    std::vector<std::optional<size_t>> left_;
    bool isSettled_ = false;
};

} // namespace satellite
