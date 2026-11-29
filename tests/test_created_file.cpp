// SPDX-License-Identifier: LGPL-3.0-or-later
//
// platform/posix/created_file.h: a file opened for writing carries its mode
// before anything is written to it, whatever the umask or an earlier file
// allowed, so a private key is never readable by others while it is written.
#include "platform/posix/created_file.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "test_util.h"

namespace {

constexpr mode_t PRIVATE_MODE = 0600;
constexpr mode_t PUBLIC_MODE = 0644;
constexpr mode_t PERMISSION_BITS = 0777;

// The path is built once, here, so the destructor only removes it and cannot throw.
struct TempDir {
    std::string path;
    std::filesystem::path root;
    TempDir() {
        char tmpl[] = "/tmp/satellite-created-XXXXXX";
        const char* made = ::mkdtemp(tmpl);
        path = made != nullptr ? made : "";
        root = path;
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        if (!root.empty()) satellite::test::removeTestDir(root);
    }
};

// The mode of the open file itself, read before it is closed.
mode_t openModeOf(std::FILE* f) {
    struct stat st{};
    if (::fstat(::fileno(f), &st) != 0) return 0;
    return st.st_mode & PERMISSION_BITS;
}

void test_a_new_file_is_born_with_its_mode() {
    TEST("created file: a new file carries 0600 while open, under umask 0");
    const TempDir dir;
    const mode_t previous = ::umask(0);
    std::FILE* f = satellite::posix::createFileForWrite((dir.path + "/key").c_str(), PRIVATE_MODE);
    ::umask(previous);
    EXPECT(f != nullptr);
    if (f == nullptr) return;
    EXPECT_EQ(openModeOf(f), PRIVATE_MODE);
    EXPECT_EQ(std::fclose(f), 0);
}

void test_an_existing_wider_file_is_narrowed_before_it_is_written() {
    TEST("created file: an existing 0644 file is 0600 before the first byte");
    const TempDir dir;
    const std::string path = dir.path + "/key";
    std::FILE* old = std::fopen(path.c_str(), "wb");
    EXPECT(old != nullptr);
    if (old == nullptr) return;
    EXPECT_EQ(std::fclose(old), 0);
    EXPECT_EQ(::chmod(path.c_str(), PUBLIC_MODE), 0);

    std::FILE* f = satellite::posix::createFileForWrite(path.c_str(), PRIVATE_MODE);
    EXPECT(f != nullptr);
    if (f == nullptr) return;
    EXPECT_EQ(openModeOf(f), PRIVATE_MODE);
    EXPECT_EQ(std::fclose(f), 0);
}

void test_a_symlink_is_not_followed() {
    TEST("created file: a symlink in the file's place is refused, its target untouched");
    const TempDir dir;
    const std::string target = dir.path + "/target";
    const std::string link = dir.path + "/key";
    std::FILE* t = std::fopen(target.c_str(), "wb");
    EXPECT(t != nullptr);
    if (t == nullptr) return;
    EXPECT(std::fputs("keep", t) >= 0);
    EXPECT_EQ(std::fclose(t), 0);
    EXPECT_EQ(::symlink(target.c_str(), link.c_str()), 0);

    std::FILE* f = satellite::posix::createFileForWrite(link.c_str(), PRIVATE_MODE);
    EXPECT(f == nullptr);
    if (f != nullptr) EXPECT_EQ(std::fclose(f), 0);
    EXPECT_EQ(std::filesystem::file_size(target), std::uintmax_t{4});
}

} // namespace

int main() {
    return satellite::test::runMain("test_created_file", [] {
        test_a_new_file_is_born_with_its_mode();
        test_an_existing_wider_file_is_narrowed_before_it_is_written();
        test_a_symlink_is_not_followed();
    });
}
