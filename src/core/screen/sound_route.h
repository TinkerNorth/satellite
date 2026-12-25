// SPDX-License-Identifier: LGPL-3.0-or-later

// Which way the PC's sound goes (docs/contract.md, "The sound's route"). Pure: from the
// route, where the picture is and what happened to the next route; and from a route to
// where the sound is. Only a write puts it on a device.
#pragma once

#include <cstdint>

namespace satellite::screen {

using DeviceRef = uint32_t; // 0 is no device

enum class SoundTarget : uint8_t { None, Self, Other, Picture };

// Where the picture or the sound is.
struct Place {
    enum class Kind : uint8_t { None, Device, Cast };
    Kind kind = Kind::None;
    uint32_t ref = 0; // a DeviceRef or a CastRef
    bool operator==(const Place&) const = default;
    constexpr bool isDevice(DeviceRef device) const noexcept {
        return kind == Kind::Device && ref == device;
    }
};

enum class SoundRouteKind : uint8_t {
    Picture, // where the picture is
    Device,  // `holder` took it for itself, and the picture is not there
    None,    // off while a picture shows
};

struct SoundRoute {
    SoundRouteKind kind = SoundRouteKind::Picture;
    DeviceRef holder = 0;
    bool operator==(const SoundRoute&) const = default;
    constexpr bool isHeldBy(DeviceRef device) const noexcept {
        return kind == SoundRouteKind::Device && holder == device;
    }
};

// The route after the picture came to be at `picture`, whoever moved it or stopped it.
constexpr SoundRoute routeWithPictureAt(const SoundRoute& route, const Place& picture) noexcept {
    switch (route.kind) {
    case SoundRouteKind::Picture:
        break;
    case SoundRouteKind::Device:
        // The two are one thing there.
        if (picture.isDevice(route.holder)) break;
        return route;
    case SoundRouteKind::None:
        // Nothing is left to silence, and the next app played has its sound.
        if (picture.kind == Place::Kind::None) break;
        return route;
    }
    return {};
}

// `caller` wrote `audio`, and its write left the picture at `picture`.
constexpr SoundRoute routeAfterWrite(const SoundRoute& route, SoundTarget audio, DeviceRef caller,
                                     const Place& picture) noexcept {
    SoundRoute next;
    switch (audio) {
    case SoundTarget::Picture:
        break;
    case SoundTarget::Self:
        next = {SoundRouteKind::Device, caller};
        break;
    case SoundTarget::None:
        next = {SoundRouteKind::None, 0};
        break;
    case SoundTarget::Other:
        if (route.kind == SoundRouteKind::Device && route.holder != caller) next = route;
        break;
    }
    return routeWithPictureAt(next, picture);
}

// `device` lost what it had without asking, which left the picture at `picture`. A
// sound it held for itself goes nowhere by itself: it would start another device.
constexpr SoundRoute routeAfterLoss(const SoundRoute& route, DeviceRef device,
                                    const Place& picture) noexcept {
    return routeWithPictureAt(route.isHeldBy(device) ? SoundRoute{SoundRouteKind::None, 0} : route,
                              picture);
}

constexpr Place soundPlace(const SoundRoute& route, const Place& picture) noexcept {
    switch (route.kind) {
    case SoundRouteKind::Picture:
        return picture;
    case SoundRouteKind::Device:
        return {Place::Kind::Device, route.holder};
    case SoundRouteKind::None:
        break;
    }
    return {};
}

} // namespace satellite::screen
