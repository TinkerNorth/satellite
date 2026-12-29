// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/app_state.h"
#include "net/net_compat.h"

#include <functional>

class SessionService;
class IClientTransport;

void receiverThread(SessionService& svc, IClientTransport& client);
void wakeReceiver();
void wakeMaintenance() noexcept;
void setListeningStateCallback(std::function<void()> cb);

#ifdef SATELLITE_BUILD_TESTS
void runMaintenanceLoopForTest(SessionService& svc);
#endif
