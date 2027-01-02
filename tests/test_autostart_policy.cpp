// SPDX-License-Identifier: LGPL-3.0-or-later
// core/autostart_policy.h: whose entry it is, and what may be done to it.
#include "core/autostart_policy.h"
#include "test_util.h"

#include <set>
#include <string>
#include <utility>

namespace {

using satellite::EntryOwner;
using satellite::EntryStep;
using enum satellite::EntryOwner;
using enum satellite::EntryStep;

struct Case {
    bool isOn;
    EntryOwner owner;
    EntryStep onSwitch;
    EntryStep atStart;
    bool startsAtLogin;
};

constexpr Case CASES[] = {
    {false, Nobody, Leave, Leave, false},      {false, Ours, Remove, Leave, true},
    {false, OursOldForm, Remove, Write, true}, {false, Gone, Remove, Leave, false},
    {false, Another, Leave, Leave, false},

    {true, Nobody, Write, Leave, false},       {true, Ours, Write, Leave, true},
    {true, OursOldForm, Write, Write, true},   {true, Gone, Write, Write, true},
    {true, Another, Write, Leave, false},
};

constexpr const char* OWNERS[] = {"nobody's", "ours", "ours in an old form", "of one that is gone",
                                  "another's"};

void testEveryCase() {
    std::set<std::pair<bool, EntryOwner>> seen;
    for (const Case& is : CASES) {
        TEST(std::string("the setting is ") + (is.isOn ? "on" : "off") + ", the entry is " +
             OWNERS[static_cast<size_t>(is.owner)]);
        seen.insert({is.isOn, is.owner});
        EXPECT(satellite::entryStepOnSwitch(is.isOn, is.owner) == is.onSwitch);
        EXPECT(satellite::entryStepAtStart(is.isOn, is.owner) == is.atStart);
        EXPECT_EQ(satellite::startsAtLogin(is.isOn, is.owner), is.startsAtLogin);
    }
    TEST("the table has every case once");
    EXPECT_EQ(seen.size(), std::size(CASES));
    EXPECT_EQ(seen.size(), 2 * std::size(OWNERS));
}

void testWhatAlwaysHolds() {
    TEST("without the person, another's entry is never touched, and none is made or taken away");
    for (const Case& is : CASES) {
        if (is.owner == Another || is.owner == Nobody) EXPECT(is.atStart == Leave);
        EXPECT(is.atStart != Remove);
    }
    TEST("one that is taken away was never another's");
    for (const Case& is : CASES) {
        if (is.onSwitch == Remove) EXPECT(is.owner != Another && is.owner != Nobody);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_autostart_policy", [] {
        testEveryCase();
        testWhatAlwaysHolds();
    });
}
