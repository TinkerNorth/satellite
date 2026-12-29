// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal shared JSON helpers for the split screen_*_json.cpp translation units.
#pragma once

#include "net/screen_json.h"

#include <optional>
#include <string>
#include <vector>

namespace satellite::screen::detail {

const char* codecName(VideoCodec codec);
const char* cipherName(MediaCipher cipher);
const char* whereName(Where where);
const char* routeName(SoundRouteKind route);
const char* endedWhatName(EndedWhat what);
const char* standingName(cast::CastStanding standing);
const char* troubleName(cast::CastTrouble trouble);

JsonOut appJson(const FoundApp& app, const std::string& desktopName);
JsonOut libraryAppJson(const FoundApp& app, const std::string& desktopName);
JsonOut appsJson(const std::vector<ShownApp>& apps, const std::string& desktopName);
JsonOut currentAppJson(const std::optional<FoundApp>& app, bool starting);
JsonOut videoJson(const VideoParams& video);
JsonOut audioJson(uint8_t channels, std::optional<SoundStrategy> soundStrategy = std::nullopt,
                  std::optional<uint8_t> capturedChannels = std::nullopt,
                  std::optional<bool> recovering = std::nullopt,
                  std::optional<bool> soundStrategyLocked = std::nullopt);
JsonOut telemetryJson(const StreamTelemetry& tel, bool omitNullLoss = false);
JsonOut vdisplayDriverJson(const VirtualDisplayDriverInfo& driver);
JsonOut castDeviceJson(const CastDevice& device);
JsonOut multiStreamViewJson(const DomainMultiStreamView& view, bool adminView);
JsonOut sourceJson(const HostScreen& screen);

} // namespace satellite::screen::detail
