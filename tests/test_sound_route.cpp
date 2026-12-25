// SPDX-License-Identifier: LGPL-3.0-or-later
// The sound's route as the contract's tables give it, a case for each row.
#include "core/screen/sound_route.h"
#include "test_util.h"

#include <initializer_list>

using namespace satellite::screen;

namespace {

constexpr DeviceRef PHONE = 11;
constexpr DeviceRef TV = 22;
constexpr DeviceRef TABLET = 33;
constexpr Place NOWHERE{};
constexpr Place ON_PHONE{Place::Kind::Device, PHONE};
constexpr Place ON_TV{Place::Kind::Device, TV};
constexpr Place ON_CAST{Place::Kind::Cast, 7};
constexpr SoundRoute WITH_PICTURE{};
constexpr SoundRoute OFF{SoundRouteKind::None, 0};
constexpr SoundRoute heldBy(DeviceRef device) { return {SoundRouteKind::Device, device}; }

const std::initializer_list<SoundRoute> ROUTES{WITH_PICTURE, OFF, heldBy(PHONE), heldBy(TV),
                                               heldBy(TABLET)};
const std::initializer_list<Place> PLACES{NOWHERE, ON_PHONE, ON_TV, ON_CAST};

void testWhereItIs() {
    TEST("route picture: the sound is where the picture is");
    for (const Place& picture : PLACES) EXPECT(soundPlace(WITH_PICTURE, picture) == picture);

    TEST("route device: the sound is on the device that took it, wherever the picture is");
    for (const Place& picture : PLACES) EXPECT(soundPlace(heldBy(PHONE), picture) == ON_PHONE);

    TEST("route none: the sound is nowhere");
    for (const Place& picture : PLACES) EXPECT(soundPlace(OFF, picture) == NOWHERE);
}

void testWrites() {
    TEST("a write of picture: the route is picture");
    for (const SoundRoute& route : ROUTES) {
        for (const Place& picture : PLACES) {
            EXPECT(routeAfterWrite(route, SoundTarget::Picture, PHONE, picture) == WITH_PICTURE);
        }
    }

    TEST("a write of self that leaves the picture on the same device: the route is picture");
    EXPECT(routeAfterWrite(OFF, SoundTarget::Self, PHONE, ON_PHONE) == WITH_PICTURE);

    TEST("a write of self with the picture elsewhere or nowhere: the route is that device");
    for (const Place& picture : {NOWHERE, ON_TV, ON_CAST}) {
        EXPECT(routeAfterWrite(heldBy(TABLET), SoundTarget::Self, PHONE, picture) == heldBy(PHONE));
    }

    TEST("a write of none while a picture shows: the route is none");
    for (const Place& picture : {ON_PHONE, ON_TV, ON_CAST}) {
        EXPECT(routeAfterWrite(WITH_PICTURE, SoundTarget::None, PHONE, picture) == OFF);
    }

    TEST("a write of none with the picture nowhere: the route is picture");
    EXPECT(routeAfterWrite(heldBy(PHONE), SoundTarget::None, PHONE, NOWHERE) == WITH_PICTURE);

    TEST("a write of other while another device holds the sound: the route is unchanged");
    for (const Place& picture : {NOWHERE, ON_PHONE, ON_CAST}) {
        EXPECT(routeAfterWrite(heldBy(TV), SoundTarget::Other, PHONE, picture) == heldBy(TV));
    }

    TEST("a write of other with nobody holding the sound, or the writer: the route is picture");
    for (const SoundRoute& route : {WITH_PICTURE, OFF, heldBy(PHONE)}) {
        EXPECT(routeAfterWrite(route, SoundTarget::Other, PHONE, ON_TV) == WITH_PICTURE);
    }
}

void testMovesByItself() {
    TEST("the picture stops everywhere while the route is none: picture");
    EXPECT(routeWithPictureAt(OFF, NOWHERE) == WITH_PICTURE);
    EXPECT(routeWithPictureAt(OFF, ON_CAST) == OFF);

    TEST("the holder is lost while a picture shows: none");
    for (const Place& picture : {ON_TV, ON_CAST}) {
        EXPECT(routeAfterLoss(heldBy(PHONE), PHONE, picture) == OFF);
    }

    TEST("the holder is lost and no picture shows: picture");
    EXPECT(routeAfterLoss(heldBy(PHONE), PHONE, NOWHERE) == WITH_PICTURE);

    TEST("another device is lost: the holder keeps the sound");
    EXPECT(routeAfterLoss(heldBy(PHONE), TV, NOWHERE) == heldBy(PHONE));
    EXPECT(routeAfterLoss(OFF, TV, NOWHERE) == WITH_PICTURE);

    TEST("the picture comes to the device that holds the sound: picture");
    EXPECT(routeWithPictureAt(heldBy(PHONE), ON_PHONE) == WITH_PICTURE);
    EXPECT(routeAfterWrite(heldBy(PHONE), SoundTarget::Other, TV, ON_PHONE) == WITH_PICTURE);

    TEST("nothing that is not a write puts the sound on a device that did not have it");
    for (const SoundRoute& route : ROUTES) {
        for (const Place& before : PLACES) {
            // Every state there is: a holder never has the picture too.
            if (routeWithPictureAt(route, before) != route) continue;
            const Place had = soundPlace(route, before);
            for (const DeviceRef lost : {PHONE, TV, TABLET}) {
                // A loss leaves the picture where it was, or takes it away.
                for (const Place& after : {before, NOWHERE}) {
                    const Place has = soundPlace(routeAfterLoss(route, lost, after), after);
                    EXPECT(has.kind == Place::Kind::None || has == had);
                }
            }
        }
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_sound_route", [] {
        testWhereItIs();
        testWrites();
        testMovesByItself();
    });
}
