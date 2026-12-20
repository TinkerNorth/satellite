// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/event_broadcaster.h"
#include "httplib.h"

#include <cstddef>
#include <memory>
#include <string>

namespace satellite {

// Bounded thread pools keep idle thread count and virtual stack reservation
// small while bursting dynamically for concurrent SSE streams and API traffic.
inline constexpr size_t ADMIN_HTTP_BASE_THREADS = 2;
inline constexpr size_t ADMIN_HTTP_MAX_THREADS = 16;
inline constexpr size_t CLIENT_HTTP_BASE_THREADS = 1;
inline constexpr size_t CLIENT_HTTP_MAX_THREADS = 8;

void serveEventStreams(httplib::Server& server, const std::string& path,
                       const std::shared_ptr<EventBroadcaster>& streams);

} // namespace satellite
