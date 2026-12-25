// SPDX-License-Identifier: LGPL-3.0-or-later
// What the rest of the program, and its clients, know a Cast device by.
#include "net/cast_roster.h"

#include "test_util.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

using satellite::cast::AnnouncedDevice;
using satellite::cast::CastRoster;
using satellite::cast::castTarget;
using satellite::screen::CastDevice;
using satellite::screen::CastRef;

namespace {

const std::string& thisPc() {
    static const std::string id = "00112233445566778899aabbccddeeff";
    return id;
}

AnnouncedDevice tv(const std::string& id, const std::string& name, uint32_t address = 1) {
    return {id, name, "Chromecast", {address}, 8009};
}

void aTargetIsTheDevicesForGood() {
    TEST("a device's target is the same each time, and another on another PC");
    const std::string target = castTarget(thisPc(), "aa01");
    // SHA-256 of the machine id, a zero byte and the device's id, as another tool gives it.
    EXPECT_EQ(target, std::string("cast:c8ad591413ba44c3"));
    EXPECT(castTarget(thisPc(), "aa01") == target);
    EXPECT(castTarget("ff112233445566778899aabbccddeeff", "aa01") != target);
    EXPECT(castTarget(thisPc(), "aa02") != target);

    TEST("nothing of it runs into the other: no two pairs make one text");
    EXPECT(castTarget("ab", "cd") != castTarget("abc", "d"));

    TEST("ten thousand devices have ten thousand targets");
    std::set<std::string> targets;
    for (int i = 0; i < 10'000; i++) targets.insert(castTarget(thisPc(), std::to_string(i)));
    EXPECT_EQ(targets.size(), size_t{10'000});
}

void aDeviceKeepsItsNumber() {
    TEST("what is found is told with its name, its model and where it is, and not its own id");
    CastRoster roster(thisPc());
    const std::vector<CastDevice> found = roster.meet({tv("aa01", "Living room TV", 7)}, {});
    EXPECT_EQ(found.size(), size_t{1});
    const CastDevice& living = found.front();
    EXPECT(living.ref != 0);
    EXPECT_EQ(living.target, castTarget(thisPc(), "aa01"));
    EXPECT_EQ(living.name, std::string("Living room TV"));
    EXPECT_EQ(living.model, std::string("Chromecast"));
    EXPECT(living.addresses == std::vector<uint32_t>{7});

    TEST("another gets another number; one that comes back, with another name and place, its own");
    const auto both = roster.meet({tv("bb02", "Bedroom TV"), tv("aa01", "Living room TV")}, {});
    EXPECT(both.size() == 2 && both[1].ref == living.ref && both[0].ref != living.ref);
    EXPECT(roster.meet({}, {}).empty());
    const auto back = roster.meet({tv("aa01", "Big TV", 9)}, {});
    EXPECT(back.size() == 1 && back[0].ref == living.ref && back[0].name == "Big TV");

    TEST("a device is found by its number while it is away too, as it was last seen");
    const AnnouncedDevice* known = roster.find(living.ref);
    EXPECT(known != nullptr && known->id == "aa01" && known->addresses == std::vector<uint32_t>{9});
    known = roster.find(both[0].ref);
    EXPECT(known != nullptr && known->name == "Bedroom TV");
    EXPECT(roster.find(0) == nullptr);
    EXPECT(roster.find(living.ref + 1000) == nullptr);
}

void strangersAreForgotten() {
    TEST("a network that makes up devices without end fills no memory, and no number comes back");
    CastRoster roster(thisPc());
    const CastRef playing = roster.meet({tv("aa01", "Living room TV")}, {}).front().ref;
    std::set<CastRef> given{playing};
    constexpr int STRANGERS = 5000;
    CastRef last = 0;
    for (int i = 0; i < STRANGERS; i++) {
        last = roster.meet({tv("stranger " + std::to_string(i), "TV")}, {playing}).front().ref;
        given.insert(last);
    }
    EXPECT_EQ(given.size(), size_t{STRANGERS + 1});
    int known = 0;
    for (const CastRef ref : given) known += roster.find(ref) != nullptr ? 1 : 0;
    EXPECT_TELLING(known <= 300, known << " are remembered");

    TEST("the one with a picture on it and the one around now stay");
    EXPECT(roster.find(playing) != nullptr);
    EXPECT(roster.find(last) != nullptr);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_roster", [] {
        aTargetIsTheDevicesForGood();
        aDeviceKeepsItsNumber();
        strangersAreForgotten();
    });
}
