// SPDX-License-Identifier: LGPL-3.0-or-later
// net/own_files.cpp, over real files: what is read, what lies there afterwards, and that nothing
// unread is ever written over, moved or deleted.
#include "net/own_files.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using satellite::FileState;
using satellite::Keeps;
using satellite::OwnFiles;
using satellite::StartFrom;
using satellite::test::Unreadable;
using Contents = OwnFiles::Contents;

fs::path freshFolder() {
    static int count = 0;
    fs::path folder = satellite::test::ownFolder() / satellite::test::foreignName();
    folder += std::to_string(++count);
    fs::create_directories(folder);
    return folder;
}

void put(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

// Nothing: there is no such file.
std::optional<std::string> bytesOf(const fs::path& path) {
    if (!fs::exists(path)) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

fs::path withEnd(fs::path path, const char* end) { return path += end; }
fs::path copyOf(const fs::path& path) { return withEnd(path, ".bak"); }

bool isGood(const Contents& contents) {
    for (const satellite::SecretText& one : contents) {
        if (!one.view().starts_with("good")) return false;
    }
    return true;
}

// `what` lies at `path`, and where it cannot be read it is as good as any.
std::unique_ptr<Unreadable> lay(const fs::path& path, FileState what, const std::string& whose) {
    if (what == FileState::Absent) return nullptr;
    put(path, (what == FileState::Damaged ? "broken " : "good ") + whose);
    return what == FileState::Unreadable ? std::make_unique<Unreadable>(path) : nullptr;
}

struct Outcome {
    FileState file;
    FileState copy;
    StartFrom from;
    bool isSettled;
    // What lies there after the reading; nothing: no such file.
    std::optional<std::string> fileHas;
    std::optional<std::string> copyHas;
    std::optional<std::string> fileAside;
    std::optional<std::string> copyAside;
};

// The two files of an outcome in a folder of their own, held where they are not to be read.
struct Laid {
    explicit Laid(const Outcome& is)
        : path(freshFolder() / "settings.json"), fileHeld(lay(path, is.file, "file")),
          copyHeld(lay(copyOf(path), is.copy, "copy")) {}

    void letGo() {
        fileHeld.reset();
        copyHeld.reset();
    }

    fs::path path;
    std::unique_ptr<Unreadable> fileHeld;
    std::unique_ptr<Unreadable> copyHeld;
};

void testEveryOutcome() {
    using enum FileState;
    const std::string file = "good file";
    const std::string copy = "good copy";
    const std::string badFile = "broken file";
    const std::string badCopy = "broken copy";
    const auto none = std::nullopt;
    const Outcome outcomes[] = {
        {Read, Read, StartFrom::File, true, file, file, none, none},
        {Read, Absent, StartFrom::File, true, file, file, none, none},
        {Read, Damaged, StartFrom::File, true, file, file, none, none},
        {Read, Unreadable, StartFrom::File, true, file, copy, none, none},

        {Absent, Read, StartFrom::Copy, true, copy, copy, none, none},
        {Absent, Absent, StartFrom::Nothing, true, none, none, none, none},
        {Absent, Damaged, StartFrom::Nothing, true, none, none, none, badCopy},
        {Absent, Unreadable, StartFrom::Nothing, false, none, copy, none, none},

        {Damaged, Read, StartFrom::Copy, true, copy, copy, badFile, none},
        {Damaged, Absent, StartFrom::Nothing, true, none, none, badFile, none},
        {Damaged, Damaged, StartFrom::Nothing, true, none, none, badFile, badCopy},
        {Damaged, Unreadable, StartFrom::Nothing, false, badFile, copy, none, none},

        {Unreadable, Read, StartFrom::Copy, false, file, copy, none, none},
        {Unreadable, Absent, StartFrom::Nothing, false, file, none, none, none},
        {Unreadable, Damaged, StartFrom::Nothing, false, file, badCopy, none, none},
        {Unreadable, Unreadable, StartFrom::Nothing, false, file, copy, none, none},
    };
    constexpr const char* NAMES[] = {"absent", "read", "damaged", "unreadable"};
    for (const Outcome& is : outcomes) {
        const std::string what = std::string("file ") + NAMES[static_cast<size_t>(is.file)] +
                                 ", copy " + NAMES[static_cast<size_t>(is.copy)];
        {
            TEST(what + ": what it starts from, and what lies there then");
            Laid laid(is);
            OwnFiles files({{laid.path}});
            const OwnFiles::Found found = files.read(&isGood);
            EXPECT(found.from == is.from);
            EXPECT(found.file == is.file);
            EXPECT_EQ(files.isSettled(), is.isSettled);
            const std::string& start = is.from == StartFrom::File ? file : copy;
            EXPECT(found.contents ==
                   (is.from == StartFrom::Nothing ? Contents{} : Contents{start}));
            EXPECT_EQ(found.keptAs.empty(), !is.fileAside && !is.copyAside);
            laid.letGo();
            EXPECT(bytesOf(laid.path) == is.fileHas);
            EXPECT(bytesOf(copyOf(laid.path)) == is.copyHas);
            EXPECT(bytesOf(withEnd(laid.path, ".damaged-1")) == is.fileAside);
            EXPECT(bytesOf(withEnd(copyOf(laid.path), ".damaged-1")) == is.copyAside);
        }
        {
            TEST(what + ": whether it may be saved, and the file while it may not");
            Laid laid(is);
            OwnFiles files({{laid.path}});
            files.read(&isGood);
            EXPECT_EQ(files.save({"good save"}), is.isSettled);
            laid.letGo();
            // Not either once it could be read: nobody has.
            EXPECT_EQ(files.save({"good save"}), is.isSettled);
            EXPECT(bytesOf(laid.path) == (is.isSettled ? "good save" : is.fileHas));
            EXPECT(bytesOf(copyOf(laid.path)) == (is.isSettled ? "good save" : is.copyHas));
        }
    }
}

// What is there and is no file to read, or may be there for all anybody knows.
void testWhatCannotBeLookedInto() {
    const fs::path folder = freshFolder();
    const auto expectUnread = [](const fs::path& path) {
        OwnFiles files({{path}}, Keeps::NoCopy);
        EXPECT(files.read(&isGood).file == FileState::Unreadable);
        EXPECT(!files.save({"good"}));
    };
    TEST("a folder that is not there may have the file, once it is there");
    expectUnread(folder / "not mounted" / "settings.json");
    EXPECT(!fs::exists(folder / "not mounted"));

    TEST("a folder of the file's name is no file");
    fs::create_directories(folder / "settings.json");
    expectUnread(folder / "settings.json");
    EXPECT(fs::is_directory(folder / "settings.json"));

    TEST("a name without a folder is nowhere, and never the current folder's");
    const fs::path before = fs::current_path();
    fs::current_path(folder);
    expectUnread("nowhere.json");
    EXPECT(!fs::exists(folder / "nowhere.json"));
    expectUnread({});
    fs::current_path(before);

#ifndef _WIN32
    TEST("a symbolic link is never followed, whether it leads somewhere or nowhere");
    fs::create_symlink(folder / "elsewhere.json", folder / "link.json");
    expectUnread(folder / "link.json");
    EXPECT(fs::is_symlink(folder / "link.json"));
    EXPECT(!fs::exists(folder / "elsewhere.json"));

    put(folder / "elsewhere.json", "good elsewhere");
    expectUnread(folder / "link.json");
    EXPECT(fs::is_symlink(folder / "link.json"));
    EXPECT(bytesOf(folder / "elsewhere.json") == "good elsewhere");

    TEST("a pipe is not waited for");
    EXPECT_EQ(mkfifo((folder / "pipe.json").c_str(), 0600), 0);
    expectUnread(folder / "pipe.json");
#endif
}

void testDamage() {
    const fs::path path = freshFolder() / "settings.json";
    TEST("an older damaged file keeps its name, and the next one gets another");
    for (const char* const damage : {"", "broken again"}) {
        put(path, damage);
        fs::remove(copyOf(path));
        OwnFiles files({{path}});
        const OwnFiles::Found found = files.read(&isGood);
        EXPECT(found.file == FileState::Damaged && found.from == StartFrom::Nothing);
        EXPECT(files.save({"good"}));
    }
    EXPECT(bytesOf(withEnd(path, ".damaged-1")) == "");
    EXPECT(bytesOf(withEnd(path, ".damaged-2")) == "broken again");
    EXPECT(bytesOf(path) == "good");

    TEST("where the damaged file cannot be set aside it stays, and nothing is written over it");
    put(path, "broken and fixed in its place");
#ifdef _WIN32
    const HANDLE reader = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
    EXPECT_EQ(chmod(path.parent_path().c_str(), 0500), 0);
#endif
    OwnFiles files({{path}});
    EXPECT(files.read(&isGood).from == StartFrom::Copy);
    EXPECT(!files.isSettled() && !files.save({"good save"}));
#ifdef _WIN32
    CloseHandle(reader);
#else
    EXPECT_EQ(chmod(path.parent_path().c_str(), 0700), 0);
#endif
    EXPECT(bytesOf(path) == "broken and fixed in its place");
    EXPECT(files.read(&isGood).keptAs == withEnd(path, ".damaged-3"));
    EXPECT(files.isSettled());
}

void testWhoElseWrites() {
    const fs::path path = freshFolder() / "settings.json";
    OwnFiles files({{path}});
    TEST("nothing is written before anything was read");
    EXPECT(!files.isSettled() && !files.save({"good"}));
    EXPECT(!fs::exists(path));

    TEST(
        "a file that has come since is read before it is written over, and so is one that somebody "
        "else has changed, or taken away");
    EXPECT(files.read(&isGood).file == FileState::Absent);
    put(path, "good from a backup");
    for (const char* const theirs : {"good from a backup", "good by hand", ""}) {
        if (*theirs == '\0') {
            fs::remove(path);
        } else {
            put(path, theirs);
        }
        EXPECT(!files.save({"good save"}));
        EXPECT(!files.isSettled());
        const OwnFiles::Found found = files.read(&isGood);
        EXPECT(found.contents == Contents{*theirs == '\0' ? "good save" : theirs});
        EXPECT(files.save({"good save"}));
        EXPECT(bytesOf(path) == "good save");
    }

    TEST("a file that is held when it is to be written is left alone, and written once it is not");
    {
        const Unreadable held(path);
        EXPECT(!files.save({"good later"}));
    }
    EXPECT(bytesOf(path) == "good save");
    EXPECT(files.save({"good later"}));
    EXPECT(bytesOf(path) == "good later");
}

void testCopies() {
    const fs::path folder = freshFolder();
    const fs::path path = folder / "settings.json";
    TEST("each save is in the copy too, so that what was taken away in it does not come back");
    {
        OwnFiles files({{path}});
        files.read(&isGood);
        EXPECT(files.save({"good, two devices"}));
        EXPECT(files.save({"good, one device"}));
    }
    EXPECT(bytesOf(copyOf(path)) == "good, one device");
    put(path, "broken");
    EXPECT(OwnFiles({{path}}).read(&isGood).contents == Contents{"good, one device"});

    TEST("the copy does not stand in for a file that somebody has written since and made none, as "
         "an "
         "older Satellite does");
    put(path, "good, and a device less");
    fs::last_write_time(copyOf(path), fs::last_write_time(path) - std::chrono::seconds(10));
    {
        const Unreadable held(path);
        OwnFiles files({{path}});
        EXPECT(files.read(&isGood).from == StartFrom::Nothing);
        EXPECT(!files.isSettled());
    }
    EXPECT(OwnFiles({{path}}).read(&isGood).contents == Contents{"good, and a device less"});
    EXPECT(bytesOf(copyOf(path)) == "good, and a device less");

    TEST("a copy that cannot be written does not keep the file from being saved");
    fs::remove(copyOf(path));
    fs::create_directories(copyOf(path) / "in the way");
    OwnFiles files({{path}});
    EXPECT(files.read(&isGood).from == StartFrom::File);
    EXPECT(files.save({"good save"}));
    EXPECT(bytesOf(path) == "good save");

    TEST("a file that is of no use once it is damaged has no copy");
    const fs::path journal = folder / "journal.json";
    OwnFiles without({{journal}}, Keeps::NoCopy);
    without.read(&isGood);
    EXPECT(without.save({"good"}));
    EXPECT(!fs::exists(copyOf(journal)));
    put(journal, "broken");
    EXPECT(without.read(&isGood).from == StartFrom::Nothing);
    EXPECT(bytesOf(withEnd(journal, ".damaged-1")) == "broken");

#ifndef _WIN32
    TEST("a secret is its owner's alone in the copy and in the damaged file as well");
    const auto modeOf = [](const fs::path& of) {
        struct stat st{};
        return stat(of.c_str(), &st) == 0 ? st.st_mode & 0777U : 0U;
    };
    const fs::path key = folder / "key.pem";
    const fs::path certificate = folder / "certificate.pem";
    OwnFiles pair({{key}, {certificate, false}});
    pair.read(&isGood);
    EXPECT(pair.save({"good key", "good certificate"}));
    EXPECT_EQ(modeOf(key), mode_t{0600});
    EXPECT_EQ(modeOf(copyOf(key)), mode_t{0600});
    EXPECT_EQ(modeOf(certificate), mode_t{0644});
    EXPECT_EQ(modeOf(copyOf(certificate)), mode_t{0644});
    put(key, "broken");
    pair.read(&isGood);
    EXPECT_EQ(modeOf(withEnd(key, ".damaged-1")), mode_t{0600});
#endif
}

// Two that are of use only together.
bool areOfOneKind(const Contents& contents) {
    return contents[0].view().starts_with("good") && contents[0] == contents[1];
}

void testFilesThatBelongTogether() {
    struct Mishap {
        const char* what;
        void (*happensTo)(const fs::path& certificate, const fs::path& key);
    };
    const Mishap mishaps[] = {
        {"one is gone", [](const fs::path& c, const fs::path&) { fs::remove(c); }},
        {"the other is gone", [](const fs::path&, const fs::path& k) { fs::remove(k); }},
        {"one is damaged", [](const fs::path& c, const fs::path&) { put(c, "broken"); }},
        {"they do not belong together",
         [](const fs::path&, const fs::path& k) { put(k, "good 2"); }},
    };
    for (const Mishap& mishap : mishaps) {
        const fs::path folder = freshFolder();
        const fs::path certificate = folder / "cert.pem";
        const fs::path key = folder / "key.pem";
        OwnFiles first({{certificate, false}, {key}});
        first.read(&areOfOneKind);
        EXPECT(first.save({"good 1", "good 1"}));

        TEST(std::string("both come back from their copies where ") + mishap.what);
        mishap.happensTo(certificate, key);
        const std::optional<std::string> leftKey = bytesOf(key);
        OwnFiles files({{certificate, false}, {key}});
        const OwnFiles::Found found = files.read(&areOfOneKind);
        EXPECT(found.file == FileState::Damaged && found.from == StartFrom::Copy);
        EXPECT(found.contents == (Contents{"good 1", "good 1"}));
        EXPECT(bytesOf(certificate) == "good 1" && bytesOf(key) == "good 1");

        TEST(std::string("and what was left is kept where ") + mishap.what);
        EXPECT(bytesOf(withEnd(key, ".damaged-1")) == leftKey);
    }

    TEST("one of two cannot be read: neither is replaced, and both come from their copies");
    const fs::path folder = freshFolder();
    const fs::path certificate = folder / "cert.pem";
    const fs::path key = folder / "key.pem";
    OwnFiles files({{certificate, false}, {key}});
    files.read(&areOfOneKind);
    EXPECT(files.save({"good 1", "good 1"}));
    {
        const Unreadable held(key);
        const OwnFiles::Found found = files.read(&areOfOneKind);
        EXPECT(found.from == StartFrom::Copy && !files.isSettled());
        EXPECT(!files.save({"good 2", "good 2"}));
    }
    EXPECT(bytesOf(certificate) == "good 1" && bytesOf(key) == "good 1");

    TEST("where writing the second new file fails, the first is taken away so no half-pair stays");
    {
        const fs::path fresh = freshFolder();
        const fs::path newCert = fresh / "cert.pem";
        const fs::path newKey = fresh / "key.pem";
        fs::create_directory(fresh / "key.pem.tmp");
        OwnFiles pair({{newCert, false}, {newKey}});
        EXPECT(pair.read(&areOfOneKind).file == FileState::Absent);
        EXPECT(!pair.save({"good 1", "good 1"}));
        EXPECT(!fs::exists(newCert) && !fs::exists(newKey));
        EXPECT(pair.read(&areOfOneKind).file == FileState::Absent);
        EXPECT(!fs::exists(withEnd(newCert, ".damaged-1")));
    }

    TEST("where writing the second existing file fails, the files are unsettled until read again");
    {
        const fs::path existing = freshFolder();
        const fs::path oldCert = existing / "cert.pem";
        const fs::path oldKey = existing / "key.pem";
        OwnFiles pair({{oldCert, false}, {oldKey}});
        pair.read(&areOfOneKind);
        EXPECT(pair.save({"good 1", "good 1"}));
        fs::create_directory(existing / "key.pem.tmp");
        EXPECT(!pair.save({"good 2", "good 2"}));
        EXPECT(!pair.isSettled());
        EXPECT(!pair.save({"good 3", "good 3"}));
        fs::remove(existing / "key.pem.tmp");
        const OwnFiles::Found recovered = pair.read(&areOfOneKind);
        EXPECT(recovered.from == StartFrom::Copy &&
               recovered.contents == (Contents{"good 1", "good 1"}));
        EXPECT(bytesOf(oldCert) == "good 1" && bytesOf(oldKey) == "good 1");
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_own_files", []() -> int {
        satellite::test::beNobodySpecial();
        testEveryOutcome();
        testWhatCannotBeLookedInto();
        testDamage();
        testWhoElseWrites();
        testCopies();
        testFilesThatBelongTogether();
        return 0;
    });
}
