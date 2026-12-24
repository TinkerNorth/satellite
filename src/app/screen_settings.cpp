// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_settings.h"

#include "app/app_state.h"

#include <random>

bool screenAllowedFromConfig() { return g_configStore ? g_configStore->allowScreen() : false; }

uint16_t screenPortFromConfig() {
    return static_cast<uint16_t>(g_configStore->current()->screenPort);
}

uint32_t screenEpochStart() { return std::random_device{}(); }
