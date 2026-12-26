// SPDX-License-Identifier: LGPL-3.0-or-later

// Broker-side physical display topology guard (Layers 1 & 2 of the zero-black-screen
// safety stack): atomic display_topology_journal.json persistence, SetDisplayConfig
// snapshot & restore, CM_Enable_DevNode recovery, and startup dirty-journal replay.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/screen/display_topology_journal.h"

#include <cstdint>
#include <string>

namespace satellite::vdisplay {

class BrokerTopologyGuard {
  public:
    BrokerTopologyGuard() noexcept = default;
    ~BrokerTopologyGuard() = default;
    BrokerTopologyGuard(const BrokerTopologyGuard&) = delete;
    BrokerTopologyGuard& operator=(const BrokerTopologyGuard&) = delete;

    // Reads the on-disk journal on broker startup; if dirty and owner PID is dead
    // or boot changed, immediately restores all physical monitors.
    bool recoverDirtyJournalOnStartup(std::string& outError);

    // Captures current DISPLAYCONFIG topology, writes & flushes the atomic journal,
    // verifies the Layer-1 virtual-frame-delivered invariant, then blanks physical monitors.
    bool blankPhysicalMonitors(uint64_t ownerPid, const std::string& virtualDisplayId,
                               uint64_t virtualFramesDelivered, std::string& outError,
                               int64_t& outCode);

    // Immediately replays the saved physical topology, re-enables disabled devnodes,
    // verifies >= 1 physical output active, and clears the journal dirty flag.
    bool restorePhysicalMonitors(std::string& outError, int64_t& outCode);

    bool physicalMonitorsBlanked() const noexcept { return blanked_; }

  private:
    static std::wstring journalFilePath();
    static std::string currentBootId();
    static bool isPidAlive(uint64_t pid) noexcept;
    static bool atomicWriteFile(const std::wstring& path, const std::string& data);
    static bool readFileToString(const std::wstring& path, std::string& outData);
    static bool captureCurrentTopology(satellite::screen::DisplayTopologyJournal& outJournal,
                                       std::string& outError, int64_t& outCode);
    static bool replaySavedTopology(const satellite::screen::DisplayTopologyJournal& journal,
                                    std::string& outError, int64_t& outCode);

    bool blanked_ = false;
    satellite::screen::DisplayTopologyJournal savedJournal_{};
};

} // namespace satellite::vdisplay

#endif
