// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <cstdint>

// Both run under the session service's state lock: atomics only.
bool screenAllowedFromConfig();
// For a build with no capture and no encoder in it.
HostMediaSupport noHostMediaSupport();

// Drawn anew each start, so an epoch a client read before a restart never
// passes for the current one.
uint32_t screenEpochStart();
