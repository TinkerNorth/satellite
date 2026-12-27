// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "app/screen_service.h"
#include "core/screen/display_strategy_policy.h"

#include <cstdint>
#include <string>

// Under the session service's state lock too: an atomic only.
bool screenAllowedFromConfig();
uint16_t screenPortFromConfig();

// D-95 atomic hot readers + settings builder wired to g_configStore.
satellite::screen::DisplayStrategy screenDisplayStrategyFromConfig();
bool screenMatchClientModeFromConfig();
satellite::screen::RefreshMultiplier screenRefreshMultiplierFromConfig();
bool screenBlankPhysicalMonitorsFromConfig();
satellite::screen::HdrMode screenHdrModeFromConfig();
std::string screenPhysicalDisplayIdFromConfig();
satellite::screen::SoundStrategy screenSoundStrategyFromConfig();
satellite::screen::ScreenSettings screenSettingsFromConfig();

// Drawn anew each start, so an epoch a client read before a restart never
// passes for the current one.
uint32_t screenEpochStart();
