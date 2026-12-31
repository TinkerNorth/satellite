// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/app_state.h"
#include "net/net_compat.h"

// While the setting is on, tells `to` (network byte order) every two seconds where to find us.
void discoveryThread(uint32_t to);
void wakeDiscovery();
