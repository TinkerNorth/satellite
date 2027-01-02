// SPDX-License-Identifier: LGPL-3.0-or-later
// What Satellite has changed on the PC for a while, as its displays or where its sound goes, kept
// on the disk until it is put back: by the next start, where a crash came first.
#pragma once

#include "net/own_files.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace satellite {

// One thread at a time.
template <typename Journal> class JournalFile {
  public:
    using Serialize = std::string (*)(const Journal&);
    using Parse = std::optional<Journal> (*)(std::string_view);

    JournalFile(const std::filesystem::path& path, Serialize serialize, Parse parse)
        : folder_(path.parent_path()), file_({{path}}, Keeps::NoCopy), serialize_(serialize),
          parse_(parse) {}

    struct Found {
        bool isRead = false; // otherwise nobody knows what there is to put back
        std::optional<Journal> journal;
        std::filesystem::path keptAs; // one that was damaged
    };
    Found read() {
        Found out;
        if (isFolderAbsent()) {
            out.isRead = true;
            return out;
        }
        const auto isWhole = [this](const OwnFiles::Contents& contents) {
            return parse_(contents.front().view()).has_value();
        };
        OwnFiles::Found found = file_.read(isWhole);
        for (int tries = 1; !file_.isSettled() && tries < TRIES_AT_ONCE; ++tries) {
            std::this_thread::sleep_for(BETWEEN_TRIES);
            found = file_.read(isWhole);
        }
        out.isRead = file_.isSettled();
        if (!found.contents.empty()) out.journal = parse_(found.contents.front().view());
        out.keptAs = std::move(found.keptAs);
        return out;
    }

    // Keeps what `change` makes of what there is. False where that cannot be read or kept: then
    // nothing may be changed on the PC that it would have to put back.
    template <typename Change> bool change(const Change& change) {
        std::error_code error;
        std::filesystem::create_directories(folder_, error);
        if (!std::filesystem::is_directory(folder_, error)) return false;
        const Found found = read();
        if (!found.isRead) return false;
        Journal next = found.journal.value_or(Journal{});
        change(next);
        return file_.save({SecretText(serialize_(next))});
    }

  private:
    bool isFolderAbsent() const {
        if (!folder_.is_absolute()) return false;
        std::error_code ignored;
        return std::filesystem::symlink_status(folder_, ignored).type() ==
               std::filesystem::file_type::not_found;
    }

    const std::filesystem::path folder_;
    OwnFiles file_;
    const Serialize serialize_;
    const Parse parse_;
};

} // namespace satellite
