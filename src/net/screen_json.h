// SPDX-License-Identifier: LGPL-3.0-or-later

// The screen's JSON, both ways (docs/contract.md, "Screen, sound and apps", and the
// operator's table).
#pragma once

#include "app/screen_service.h"
#include "core/json.h"

#include <string>

namespace satellite::screen {

// False when a field is missing or is not what the contract says; `out` is then
// not to be used.
bool parseScreenRequest(const Json& body, ScreenRequest& out);
bool parseOverlayRequest(const Json& body, cast::StreamOverlayMode& out);
bool parseCreateStreamRequest(const Json& body, CreateStreamRequest& out);
bool parsePatchStreamRequest(const Json& body, PatchStreamRequest& out);

// `desktopName` is the reader's word for the PC as it is.
JsonOut screenStateJson(const ScreenDocument& document, const std::string& desktopName);
JsonOut screenLibraryJson(const ScreenService::LibraryDocument& library,
                          const std::string& desktopName);
JsonOut castTargetsJson(const CastSearch& search);
JsonOut streamEntryJson(const StreamEntry& entry, bool includeOwnerName);
JsonOut streamsRosterJson(const DomainMultiStreamView& view, bool adminView);
JsonOut displaysResponseJson(const DomainMultiStreamView& view,
                             const VirtualDisplayDriverInfo& driver,
                             bool includeFriendlyName = false);
JsonOut displaysResponseJson(const StreamRegistrySnapshot& snap,
                             const VirtualDisplayDriverInfo& driver);

JsonOut screenOverviewJson(const ScreenOverview& overview);
JsonOut screenCheckJson(const ScreenCheck& check);
// The numbers alone, no device and no app: this goes into the diagnostics file.
JsonOut screenDebugJson(ScreenService& screen);

} // namespace satellite::screen
