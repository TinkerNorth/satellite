// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardened named-pipe server for SatelliteVDisplayBroker with strict peer
// image-path & session-ID verification and Layer-2 process-death + heartbeat
// watchdog guaranteeing instant display & audio restoration on Satellite crash.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "audio_guard.h"
#include "broker_protocol.h"
#include "swdevice_owner.h"
#include "topology_guard.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace satellite::vdisplay {

class BrokerPipeServer {
  public:
    BrokerPipeServer() noexcept = default;
    ~BrokerPipeServer();
    BrokerPipeServer(const BrokerPipeServer&) = delete;
    BrokerPipeServer& operator=(const BrokerPipeServer&) = delete;

    // Runs until stop() is called or the demand-start idle timeout expires.
    int run(bool idleTimeoutEnabled);
    void requestStop() noexcept;

  private:
    bool verifyPeer(HANDLE pipe, DWORD& outClientPid, HANDLE& outClientProcess,
                    std::string& outClientSid, std::string& outRejectReason) const;
    void serveConnection(HANDLE pipe, DWORD clientPid, HANDLE clientProcess,
                         const std::string& clientSid);
    BrokerResponse handleRequest(const BrokerRequest& req, DWORD clientPid, HANDLE clientProcess,
                                 const std::string& clientSid, uint64_t& lastHeartbeatMs,
                                 bool& shouldClose);
    void emergencyCleanupSession();

    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> stopRequested_{false};
    std::string brokerExePath_;

    SwDeviceOwner swDevice_;
    BrokerTopologyGuard topologyGuard_;
    BrokerAudioGuard audioGuard_;
};

} // namespace satellite::vdisplay

#endif
