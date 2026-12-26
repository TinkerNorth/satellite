// SPDX-License-Identifier: LGPL-3.0-or-later

// Google's certificates that everything about a genuine Cast device leads up to, and the
// revocation list Chrome carries. Data, as published; core/cast/device_auth.h says what
// they are for.
#pragma once

namespace satellite::cast {

extern const char* const CAST_ROOT_PEM;
extern const char* const EUREKA_ROOT_PEM;
extern const char* const CAST_REVOCATION_ROOT_PEM;
extern const char* const KNOWN_REVOCATIONS_BASE64;

} // namespace satellite::cast
