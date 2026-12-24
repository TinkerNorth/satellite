// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_settings.h"

#include "app/app_state.h"

#include <random>

bool screenAllowedFromConfig() { return g_configStore ? g_configStore->allowScreen() : false; }

HostMediaSupport noHostMediaSupport() { return {}; }

uint32_t screenEpochStart() { return std::random_device{}(); }
