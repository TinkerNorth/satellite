// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>

// Under the session service's state lock too: an atomic only.
bool screenAllowedFromConfig();
uint16_t screenPortFromConfig();

// Drawn anew each start, so an epoch a client read before a restart never
// passes for the current one.
uint32_t screenEpochStart();
