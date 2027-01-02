// SPDX-License-Identifier: LGPL-3.0-or-later
// net/journal_file.h, with the two journals that the displays and the sound keep.
#include "core/screen/display_topology_journal.h"
#include "net/journal_file.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;
using namespace satellite::screen;
using satellite::JournalFile;
using satellite::test::Unreadable;

fs::path freshPath() {
    static int count = 0;
    fs::path folder = satellite::test::ownFolder() / satellite::test::foreignName();
    folder += std::to_string(++count);
    return folder / "state" / "journal.json"; // in folders that are not there yet
}

JournalFile<DisplayTopologyJournal> displaysIn(const fs::path& path) {
    return {path, &serializeDisplayTopologyJournal, &parseDisplayTopologyJournal};
}

JournalFile<AudioStateJournal> soundIn(const fs::path& path) {
    return {path, &serializeAudioStateJournal, &parseAudioStateJournal};
}

std::string bytesOf(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void leaveDirty(DisplayTopologyJournal& journal) {
    journal.dirty = true;
    journal.ownerPid = 4711;
    JournalDisplayOutput output;
    output.id = "disp:1";
    output.width = 2560;
    journal.outputs = {output};
}

void testWhatIsKept() {
    const fs::path path = freshPath();
    TEST("before the first change there is nothing to put back, and no folder is made");
    auto journal = displaysIn(path);
    EXPECT(journal.read().isRead && !journal.read().journal);
    EXPECT(!fs::exists(path.parent_path()));

    TEST("what is kept is there for the next start, and a change goes on top of it");
    EXPECT(journal.change(&leaveDirty));
    auto next = displaysIn(path);
    const auto found = next.read();
    DisplayTopologyJournal expected;
    leaveDirty(expected);
    EXPECT(found.isRead && found.journal == expected);
    EXPECT(next.change([](DisplayTopologyJournal& j) { j.dirty = false; }));
    expected.dirty = false;
    EXPECT(journal.read().journal == expected);
    EXPECT_EQ(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator()),
              1); // no copy, which would be out of date

    TEST("two that change it in turn lose nothing of each other");
    const fs::path shared = freshPath();
    auto one = soundIn(shared);
    auto other = soundIn(shared);
    EXPECT(one.change([](AudioStateJournal& j) { j.previousDefaultDeviceId = "speakers"; }));
    EXPECT(other.change([](AudioStateJournal& j) { j.muteAppliedBySatellite = true; }));
    EXPECT(one.change([](AudioStateJournal& j) { j.dirty = true; }));
    const auto both = other.read().journal;
    EXPECT(both && both->previousDefaultDeviceId == "speakers" && both->muteAppliedBySatellite &&
           both->dirty);
}

void testUnreadable() {
    TEST("one that cannot be read is not replaced, and what it says is there once it can be");
    const fs::path path = freshPath();
    EXPECT(displaysIn(path).change(&leaveDirty));
    const std::string before = bytesOf(path);
    auto journal = displaysIn(path);
    {
        const Unreadable held(path);
        EXPECT(!journal.read().isRead && !journal.read().journal);
        bool isAsked = false;
        EXPECT(!journal.change([&isAsked](DisplayTopologyJournal&) { isAsked = true; }));
        EXPECT(!isAsked);
    }
    EXPECT(bytesOf(path) == before);
    const auto found = journal.read();
    EXPECT(found.isRead && found.journal && found.journal->dirty);
}

void testDamaged() {
    for (const std::string broken : {"", "{", "[]", "no journal"}) {
        TEST("'" + broken + "' is kept aside, and there is nothing to put back");
        const fs::path path = freshPath();
        auto journal = displaysIn(path);
        EXPECT(journal.change(&leaveDirty));
        std::ofstream(path, std::ios::binary | std::ios::trunc) << broken;
        const auto found = journal.read();
        EXPECT(found.isRead && !found.journal);
        EXPECT(found.keptAs.filename() == "journal.json.damaged-1");
        EXPECT_EQ(bytesOf(found.keptAs), broken);
        EXPECT(journal.change(&leaveDirty));
        EXPECT(journal.read().journal.has_value());
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_journal_file", [] {
        satellite::test::beNobodySpecial();
        testWhatIsKept();
        testUnreadable();
        testDamaged();
    });
}
