// SPDX-License-Identifier: LGPL-3.0-or-later
// core/own_file_policy.h: what follows from what became of reading a file and its copy, all sixteen
// ways it can go.
#include "core/own_file_policy.h"
#include "test_util.h"

#include <string>

namespace {

using satellite::AfterReading;
using satellite::afterReading;
using satellite::FileState;
using satellite::StartFrom;

struct Row {
    FileState file;
    FileState copy;
    AfterReading next; // from, mayWrite, setFileAside, setCopyAside
};

constexpr Row ROWS[] = {
    {FileState::Read, FileState::Read, {StartFrom::File, true, false, false}},
    {FileState::Read, FileState::Absent, {StartFrom::File, true, false, false}},
    {FileState::Read, FileState::Damaged, {StartFrom::File, true, false, false}},
    {FileState::Read, FileState::Unreadable, {StartFrom::File, true, false, false}},

    {FileState::Absent, FileState::Read, {StartFrom::Copy, true, false, false}},
    {FileState::Absent, FileState::Absent, {StartFrom::Nothing, true, false, false}},
    {FileState::Absent, FileState::Damaged, {StartFrom::Nothing, true, false, true}},
    {FileState::Absent, FileState::Unreadable, {StartFrom::Nothing, false, false, false}},

    {FileState::Damaged, FileState::Read, {StartFrom::Copy, true, true, false}},
    {FileState::Damaged, FileState::Absent, {StartFrom::Nothing, true, true, false}},
    {FileState::Damaged, FileState::Damaged, {StartFrom::Nothing, true, true, true}},
    {FileState::Damaged, FileState::Unreadable, {StartFrom::Nothing, false, false, false}},

    {FileState::Unreadable, FileState::Read, {StartFrom::Copy, false, false, false}},
    {FileState::Unreadable, FileState::Absent, {StartFrom::Nothing, false, false, false}},
    {FileState::Unreadable, FileState::Damaged, {StartFrom::Nothing, false, false, false}},
    {FileState::Unreadable, FileState::Unreadable, {StartFrom::Nothing, false, false, false}},
};

const char* nameOf(FileState state) {
    constexpr const char* NAMES[] = {"absent", "read", "damaged", "unreadable"};
    return NAMES[static_cast<size_t>(state)];
}

void testEveryOutcome() {
    for (const Row& row : ROWS) {
        TEST(std::string("file ") + nameOf(row.file) + ", copy " + nameOf(row.copy));
        const AfterReading next = afterReading(row.file, row.copy);
        EXPECT(next.from == row.next.from);
        EXPECT_EQ(next.mayWrite, row.next.mayWrite);
        EXPECT_EQ(next.setFileAside, row.next.setFileAside);
        EXPECT_EQ(next.setCopyAside, row.next.setCopyAside);
    }
}

void testWhatNobodyHasRead() {
    TEST("nothing may be written while either of the two may have what nobody has read, but where "
         "the file itself was read");
    for (const Row& row : ROWS) {
        const AfterReading next = afterReading(row.file, row.copy);
        const bool isUnread = row.file == FileState::Unreadable ||
                              (row.copy == FileState::Unreadable && row.file != FileState::Read);
        EXPECT_EQ(next.mayWrite, !isUnread);
        EXPECT(next.mayWrite || (!next.setFileAside && !next.setCopyAside));
    }
}

void testWhenToLookAgain() {
    TEST("a file that cannot be had is looked for again soon at first, then less and less often, "
         "and for as long as it takes");
    constexpr int WAITS_MS[] = {250, 500, 1000, 2000, 4000, 8000, 16000, 30000, 30000};
    uint32_t failures = 0;
    for (const int ms : WAITS_MS) { EXPECT_EQ(satellite::retryDelayAfter(++failures).count(), ms); }
    EXPECT_EQ(satellite::retryDelayAfter(UINT32_MAX).count(), 30000);
    EXPECT_EQ(satellite::retryDelayAfter(0).count(), 250);
}

} // namespace

int main() {
    return satellite::test::runMain("test_own_file_policy", [] {
        testEveryOutcome();
        testWhatNobodyHasRead();
        testWhenToLookAgain();
    });
}
