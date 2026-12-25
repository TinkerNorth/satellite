// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast port of this PC: its networks, its identity, its clock and Google's authorities
// behind adapters/cast/cast_control.h.
#pragma once

#include "core/cast/cast_media_port.h"
#include "core/screen/cast_port.h"

#include <memory>
#include <string_view>

namespace satellite::cast {

// Null where no media sender is wired. `media` is the shared WebRTC media sender
// (CastMediaBridge) connected to ScreenService's shared UDP lane.
std::unique_ptr<screen::ICastPort> castPort(std::string_view version,
                                            std::shared_ptr<ICastMedia> media = nullptr);

} // namespace satellite::cast
