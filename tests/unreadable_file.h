// SPDX-License-Identifier: LGPL-3.0-or-later
// A file that is there and cannot be read, as when a virus scanner, a backup or a slip of the
// permissions is in the way. Nothing else is: whoever does not look can replace, move or delete it.
#pragma once

#include "hermetic.h"
#include "test_util.h"

#include <filesystem>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace satellite::test {

// For as long as one lives.
class Unreadable {
  public:
    explicit Unreadable(std::filesystem::path file);
    ~Unreadable();
    Unreadable(const Unreadable&) = delete;
    Unreadable& operator=(const Unreadable&) = delete;

  private:
    std::filesystem::path file_;
#ifdef _WIN32
    HANDLE reader_ = nullptr;
#else
    mode_t mode_ = 0;
#endif
};

#ifdef _WIN32

inline Unreadable::Unreadable(std::filesystem::path file)
    : file_(std::move(file)),
      reader_(CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {
    EXPECT(reader_ != INVALID_HANDLE_VALUE);
}

inline Unreadable::~Unreadable() { CloseHandle(reader_); }

inline void beNobodySpecial() {} // a file that somebody holds is held for everybody

#else

inline Unreadable::Unreadable(std::filesystem::path file) : file_(std::move(file)) {
    struct stat st{};
    EXPECT_EQ(stat(file_.c_str(), &st), 0);
    mode_ = st.st_mode & 0777U;
    EXPECT_EQ(chmod(file_.c_str(), 0), 0);
}

inline Unreadable::~Unreadable() { chmod(file_.c_str(), mode_); }

// Modes are nothing to root. Before the test's first file.
inline void beNobodySpecial() {
    constexpr uid_t NOBODY = 65534;
    if (geteuid() != 0) return;
    EXPECT_EQ(chown(ownFolder().c_str(), NOBODY, NOBODY), 0);
    EXPECT_EQ(seteuid(NOBODY), 0);
}

#endif

} // namespace satellite::test
