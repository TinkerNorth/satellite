// SPDX-License-Identifier: LGPL-3.0-or-later

// SwDeviceCreate lifecycle owner, unnamed shared-memory section allocator,
// and restricted handle duplicator for satellite-vdisplay-broker.exe.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "broker_protocol.h"
#include "SatelliteVDisplayIoctl.h"

#include <cstdint>
#include <string>

namespace satellite::vdisplay {

struct DuplicatedClientHandles {
    uint64_t controlSection = 0ULL;
    uint64_t auRingSection = 0ULL;
    uint64_t cursorSection = 0ULL;
    uint64_t orderEvent = 0ULL;
    uint64_t auReadyEvent = 0ULL;
    uint64_t cursorEvent = 0ULL;
    uint32_t auRingBytes = 0U;
};

class SwDeviceOwner {
  public:
    SwDeviceOwner() noexcept = default;
    ~SwDeviceOwner();
    SwDeviceOwner(const SwDeviceOwner&) = delete;
    SwDeviceOwner& operator=(const SwDeviceOwner&) = delete;

    // Probes whether SatelliteVDisplay.inf is installed and operational.
    bool probeDriver(BrokerResponse& outResp);

    // Creates SWD\SatelliteVDisplay (if needed), maps unnamed IPC sections into
    // WUDFHost via IOCTL, creates the virtual monitor, and duplicates minimal
    // handle rights into `clientProcess`.
    bool createSession(HANDLE clientProcess, const std::string& clientUserSid,
                       const BrokerRequest& req, DuplicatedClientHandles& outHandles,
                       VDisplayDriverStatusReply& outStatus, std::string& outError,
                       int64_t& outCode);

    bool updateMode(const BrokerRequest& req, std::string& outError, int64_t& outCode);
    bool resetPipeline(VDisplayResetKind kind, std::string& outError, int64_t& outCode);
    void destroySession() noexcept;

    bool sessionActive() const noexcept { return sessionActive_; }

  private:
    bool ensureSwDeviceCreated(std::string& outError, int64_t& outCode);
    bool openDriverDevice(std::string& outError, int64_t& outCode);
    bool createUnnamedSections(const std::string& clientUserSid, std::string& outError,
                               int64_t& outCode);
    bool queryStatusLocked(VDisplayDriverStatusReply& outStatus) noexcept;
    void closeSections() noexcept;

    HMODULE cfgMgrMod_ = nullptr;
    void* swDevice_ = nullptr; // HSWDEVICE
    HANDLE deviceHandle_ = INVALID_HANDLE_VALUE;

    HANDLE controlSection_ = nullptr;
    HANDLE auRingSection_ = nullptr;
    HANDLE cursorSection_ = nullptr;
    HANDLE orderEvent_ = nullptr;
    HANDLE auReadyEvent_ = nullptr;
    HANDLE cursorEvent_ = nullptr;
    uint32_t auRingBytes_ = 0U;
    bool sessionActive_ = false;
};

} // namespace satellite::vdisplay

#endif
