// SPDX-License-Identifier: LGPL-3.0-or-later
// net/atomic_file.cpp, which every settings file, key and journal is written with, and the writer
// under it (net/write_all.h). The disk's bad days are stand-ins for the system's own calls.
#include "hermetic.h"
#include "net/atomic_file.h"
#include "test_util.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include "net/write_all.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#endif

namespace {

using satellite::atomicWriteFilePath;
namespace fs = std::filesystem;

enum class Disk : uint8_t {
    Works,
    TakesALittle,
    IsInterrupted,
    TakesNothing,
    IsFull,
    FlushFails,
    HasNoModes
};
std::atomic<Disk> disk{Disk::Works};
std::atomic<int> writes{0};

// As long as one lives, the disk has this day.
struct BadDay {
    explicit BadDay(Disk day) {
        writes = 0;
        disk = day;
    }
    ~BadDay() { disk = Disk::Works; }
    BadDay(const BadDay&) = delete;
    BadDay& operator=(const BadDay&) = delete;
};

// A writer that goes on asking comes to an end at the hundredth call.
constexpr int ENOUGH = 100;

#ifdef _WIN32

decltype(&::WriteFile) realWriteFile = nullptr;
decltype(&::FlushFileBuffers) realFlush = nullptr;

BOOL WINAPI writeFile(HANDLE file, LPCVOID bytes, DWORD count, LPDWORD wrote, LPOVERLAPPED later) {
    const int asked = ++writes;
    switch (disk) {
    case Disk::TakesALittle:
        return realWriteFile(file, bytes, count < 3 ? count : 3, wrote, later);
    case Disk::TakesNothing:
        *wrote = 0;
        return asked < ENOUGH ? TRUE : FALSE;
    case Disk::IsFull:
        SetLastError(ERROR_DISK_FULL);
        return FALSE;
    default:
        return realWriteFile(file, bytes, count, wrote, later);
    }
}

BOOL WINAPI flush(HANDLE file) { return disk == Disk::FlushFails ? FALSE : realFlush(file); }

void standInForTheDisk() {
    using satellite::test::replaceImport;
    realWriteFile = replaceImport(L"kernel32.dll", "WriteFile", &writeFile);
    realFlush = replaceImport(L"kernel32.dll", "FlushFileBuffers", &flush);
}

#else

void standInForTheDisk() {} // the program's own write(), fsync() and fchmod(), below, come first

std::atomic<mode_t> modeAtTheLastWrite{0};

mode_t modeOf(const fs::path& path) {
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 ? st.st_mode & 0777U : 0U;
}

#endif

void put(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

std::string contentOf(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

fs::path beside(fs::path path) { return path += ".tmp"; }

fs::path freshFolder() {
    static int count = 0;
    fs::path folder = satellite::test::ownFolder() / satellite::test::foreignName();
    folder += std::to_string(++count);
    fs::create_directories(folder);
    return folder;
}

// The current folder, for as long as one lives.
struct InFolder {
    explicit InFolder(const fs::path& folder) : before(fs::current_path()) {
        fs::current_path(folder);
    }
    ~InFolder() { fs::current_path(before, ignored); }
    InFolder(const InFolder&) = delete;
    InFolder& operator=(const InFolder&) = delete;

    fs::path before;
    std::error_code ignored;
};

void testContent() {
    const fs::path file = freshFolder() / "settings.json";
    const std::string wanted[] = {"hello world", "second, of another length",
                                  std::string("a\0b\r\nc", 6), "", std::string(300'000, 'x')};
    for (const std::string& bytes : wanted) {
        TEST("a file of " + std::to_string(bytes.size()) +
             " bytes is written as given, and nothing is left beside it");
        EXPECT(atomicWriteFilePath(file, bytes));
        EXPECT(fs::exists(file) && contentOf(file) == bytes);
        EXPECT(!fs::exists(beside(file)));
    }
}

void testWhere() {
    const fs::path folder = freshFolder();
    TEST("a name without a folder is a file of the current one");
    {
        const InFolder here(folder);
        EXPECT(atomicWriteFilePath("bare.json", "here"));
    }
    EXPECT_EQ(contentOf(folder / "bare.json"), std::string("here"));

    TEST("no name, and a folder that is not there, are refused");
    EXPECT(!atomicWriteFilePath({}, "lost"));
    EXPECT(!atomicWriteFilePath(folder / "none" / "settings.json", "lost"));
    EXPECT(!fs::exists(folder / "none"));

    TEST("a folder that has the file's name stays one, and nothing is left beside it");
    fs::create_directories(folder / "settings.json" / "inside");
    EXPECT(!atomicWriteFilePath(folder / "settings.json", "lost"));
    EXPECT(fs::is_directory(folder / "settings.json" / "inside"));
    EXPECT(!fs::exists(beside(folder / "settings.json")));
}

// Whatever goes wrong, the file is as it was, and nothing lies beside it.
void expectNothingLost(const fs::path& file, const std::string& what) {
    TEST(what + ": the save fails, the old file stays, and nothing is left beside it");
    EXPECT(!atomicWriteFilePath(file, "lost"));
    EXPECT_TELLING(writes < ENOUGH, "it asked " << writes << " times");
    EXPECT_EQ(contentOf(file), std::string("kept"));
    EXPECT(!fs::exists(beside(file)));
}

void testBadDays() {
    const fs::path file = freshFolder() / "settings.json";
    put(file, "kept");
    {
        const BadDay day(Disk::TakesNothing);
        expectNothingLost(file, "a disk that takes nothing");
    }
    {
        const BadDay day(Disk::IsFull);
        expectNothingLost(file, "a disk that is full");
    }
    {
        const BadDay day(Disk::FlushFails);
        expectNothingLost(file, "a disk that cannot keep what it took");
    }
    {
        TEST("a disk that takes a little at a time gets it all");
        const BadDay day(Disk::TakesALittle);
        EXPECT(atomicWriteFilePath(file, "three bytes a time"));
        EXPECT_EQ(contentOf(file), std::string("three bytes a time"));
    }
}

#ifdef _WIN32

void testFileInUse() {
    const fs::path file = freshFolder() / "settings.json";
    put(file, "kept");
    const HANDLE reader = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    expectNothingLost(file, "a file that another program holds");
    CloseHandle(reader);
}

#else

void testWhoMayRead() {
    const fs::path file = freshFolder() / "settings.json";
    TEST("a secret is its owner's alone, also in the place of a file that others could read");
    put(file, "wide");
    EXPECT_EQ(chmod(file.c_str(), 0644), 0);
    EXPECT(atomicWriteFilePath(file, "secret"));
    EXPECT_EQ(modeOf(file), mode_t{0600});

    TEST("and from its first byte, when a wide file from a run that was cut off lies beside it");
    put(beside(file), "stale");
    EXPECT_EQ(chmod(beside(file).c_str(), 0666), 0);
    EXPECT(atomicWriteFilePath(file, "secret"));
    EXPECT_EQ(modeAtTheLastWrite.load(), mode_t{0600});
    EXPECT_EQ(modeOf(file), mode_t{0600});

    TEST("what is no secret can be read by everybody, whatever the account's mask is");
    const mode_t mask = umask(077);
    EXPECT(atomicWriteFilePath(file, "certificate", false));
    umask(mask);
    EXPECT_EQ(modeOf(file), mode_t{0644});

    put(file, "kept");
    const BadDay day(Disk::HasNoModes);
    expectNothingLost(file, "a disk that cannot keep others out");
}

void testLinksAndWaysOut() {
    const fs::path folder = freshFolder();
    const fs::path file = folder / "settings.json";
    TEST("a link that lies beside the file is not written through");
    put(folder / "victim", "untouched");
    fs::create_symlink(folder / "victim", beside(file));
    EXPECT(!atomicWriteFilePath(file, "lost"));
    EXPECT_EQ(contentOf(folder / "victim"), std::string("untouched"));

    TEST("a path that climbs out of the current folder is refused, and so is a folder's own name");
    const InFolder here(folder);
    EXPECT(!atomicWriteFilePath(fs::path("..") / "settings.json", "lost"));
    EXPECT(!fs::exists(folder.parent_path() / "settings.json"));
    EXPECT(!atomicWriteFilePath(folder / "..", "lost"));
}

void testWriteAll() {
    const fs::path file = freshFolder() / "log";
    const int fd = open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    TEST("writeAll: all of it, in one call where the system takes that much");
    writes = 0;
    EXPECT(satellite::writeAll(fd, "one, "));
    EXPECT_EQ(writes.load(), 1);
    EXPECT(satellite::writeAll(fd, ""));
    EXPECT_EQ(writes.load(), 1);

    TEST("writeAll: it goes on after a signal, and where the system took a part");
    for (const Disk day : {Disk::IsInterrupted, Disk::TakesALittle}) {
        const BadDay now(day);
        EXPECT(satellite::writeAll(fd, "two, "));
    }
    EXPECT_EQ(contentOf(file), std::string("one, two, two, "));

    TEST("writeAll: it ends where the system refuses, or takes nothing, and errno says why");
    for (const auto& [day, why] : {std::pair{Disk::IsFull, ENOSPC}, {Disk::TakesNothing, EIO}}) {
        const BadDay now(day);
        errno = 0;
        EXPECT(!satellite::writeAll(fd, "three"));
        EXPECT_EQ(errno, why);
        EXPECT_EQ(writes.load(), 1);
    }
    close(fd);
}

#endif

} // namespace

#ifndef _WIN32

static ssize_t writeOfToday(int fd, const void* bytes, size_t count) {
    static auto* const real = satellite::test::systems(&::write, "write");
    const int asked = ++writes;
    struct stat st{};
    if (fstat(fd, &st) == 0) modeAtTheLastWrite = st.st_mode & 0777U;
    switch (disk) {
    case Disk::TakesALittle:
        return real(fd, bytes, std::min(count, size_t{3}));
    case Disk::IsInterrupted:
        if (asked > 1) return real(fd, bytes, count);
        errno = EINTR;
        return -1;
    case Disk::TakesNothing:
        if (asked < ENOUGH) return 0;
        errno = EIO;
        return -1;
    case Disk::IsFull:
        errno = ENOSPC;
        return -1;
    default:
        return real(fd, bytes, count);
    }
}

// The headers of the two have different names for the last.
#ifdef __APPLE__
extern "C" ssize_t write(int fd, const void* buf, size_t nbyte) {
    return writeOfToday(fd, buf, nbyte);
}
#else
extern "C" ssize_t write(int fd, const void* buf, size_t n) { return writeOfToday(fd, buf, n); }
#endif

extern "C" int fsync(int fd) {
    static auto* const real = satellite::test::systems(&::fsync, "fsync");
    if (disk != Disk::FlushFails) return real(fd);
    errno = EIO;
    return -1;
}

extern "C" int fchmod(int fd, mode_t mode) {
    static auto* const real = satellite::test::systems(&::fchmod, "fchmod");
    if (disk != Disk::HasNoModes) return real(fd, mode);
    errno = EPERM;
    return -1;
}

#endif

int main() {
    return satellite::test::runMain("test_atomic_file", []() -> int {
        standInForTheDisk();
        testContent();
        testWhere();
        testBadDays();
#ifdef _WIN32
        testFileInUse();
#else
        testWhoMayRead();
        testLinksAndWaysOut();
        testWriteAll();
#endif
        return 0;
    });
}
