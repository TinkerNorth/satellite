// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "httplib.h"

// Stops `server` whichever point its thread has reached. stop() alone closes a
// bound socket but leaves a server that has not bound yet free to bind and
// serve forever, so the server is decommissioned as well and a later bind fails.
inline void stopHttpServer(httplib::Server& server) {
    server.stop();
    server.decommission();
}
