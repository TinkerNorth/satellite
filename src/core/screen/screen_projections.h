// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure read-only projections over ScreenDomain for:
//   * Legacy GET /api/screen (`ScreenView` + privacy-isolated `DomainMultiStreamView`)
//   * Protocol v8 GET /api/screen/streams (Admin full roster vs Guest own-only)
//   * Loopback admin Dashboard & Tray overview snapshot
//
// Enforces ERR-WIRE-06 & ERR-WIRE-09 by construction:
//   * GET /api/screen `multiStream.streams[]` ALWAYS contains caller's own streams ONLY
//     (even for Admin, guaranteeing test_routes_screen.cpp:716-722 tellsNothing()!).
//   * Anonymous `sessions[]` never contain peer deviceId, deviceName, or foreign streamId.
#pragma once

#include "core/screen/screen_domain.h"

namespace satellite::screen {

// Legacy ScreenView projection for GET /api/screen (100% compatible with ScreenDirector::view).
ScreenView projectLegacyScreenView(const ScreenDomain& domain, DeviceRef caller) noexcept;

// Privacy-safe multiStream projection for GET /api/screen:
//   * `snapshot.streams` is ALWAYS filtered strictly to `ownerDevice == caller`!
//   * `snapshot.displays` scrubs `friendlyName` for Guests and keeps `"Virtual Display N"`.
//   * `sessions` summarizes every active display anonymously.
DomainMultiStreamView projectClientScreenMultiStream(const ScreenDomain& domain, DeviceRef caller,
                                                     DeviceRole callerRole);

// Role-scoped roster projection for GET /api/screen/streams (sole client roster endpoint):
//   * Admin: full active roster (all streams, hardware `friendlyName` on displays).
//   * Guest: caller's own streams + anonymous displays/sessions.
DomainMultiStreamView projectStreamsRoster(const ScreenDomain& domain, DeviceRef caller,
                                           DeviceRole callerRole);

// Full operator snapshot for loopback :9877 Dashboard and native Tray.
DomainMultiStreamView projectAdminOverview(const ScreenDomain& domain);

} // namespace satellite::screen
