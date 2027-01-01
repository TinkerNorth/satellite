// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux IDisplayTopologyPort implementing:
//   - Multi-monitor enumeration (Hyprland j/monitors, Sway GET_OUTPUTS, X11
//     XRandR via runtime dlopen, /sys/class/drm fallback) with privacy-safe
//     opaque IDs (`disp:<hash>`) and generic client labels (`Display N`)
//   - Layer-1 zero-black-screen blanking gate (`virtualFramesDelivered >= 1`)
//   - Layer-2 atomic fsync + rename `~/.local/state/satellite/display_topology_journal.json`
//     snapshot and startup crash recovery
//   - Instant `restorePhysicalMonitors()` escape hatch
#pragma once

#include "core/screen/display_topology_journal.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "net/journal_file.h"
#include "platform/linux/screen/linux_vdisplay.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen::linuxos {

// Pure JSON parsers for Hyprland `j/monitors` and Sway `GET_OUTPUTS` (unit-tested
// without needing a live compositor).
std::vector<JournalDisplayOutput> parseHyprlandMonitorsJson(std::string_view jsonText);
std::vector<JournalDisplayOutput> parseSwayOutputsJson(std::string_view jsonText);

// Converts internal JournalDisplayOutput snapshots into privacy-safe DisplayDescriptors.
std::vector<DisplayDescriptor>
descriptorsFromLinuxOutputs(const std::vector<JournalDisplayOutput>& outputs,
                            std::string_view activeVirtualOutputName = {});

std::string linuxBootId();

// Returns the per-user state journal path
// (`~/.local/state/satellite/display_topology_journal.json`, resolved from passwd with
// `/tmp/satellite/` fallback).
std::string defaultLinuxTopologyJournalPath();

class LinuxDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit LinuxDisplayTopologyPort(std::shared_ptr<LinuxVirtualDisplayPort> vdisplay = nullptr,
                                      std::string journalPathOverride = {});
    ~LinuxDisplayTopologyPort() override;
    LinuxDisplayTopologyPort(const LinuxDisplayTopologyPort&) = delete;
    LinuxDisplayTopologyPort& operator=(const LinuxDisplayTopologyPort&) = delete;

    std::vector<DisplayDescriptor> listDisplays() override;
    bool supportsBlankingPhysical() const noexcept override;
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override;
    bool restorePhysicalMonitors(std::string& errorDetail) override;
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override;
    bool physicalMonitorsBlanked() const noexcept override {
        return physicalBlanked_.load(std::memory_order_acquire);
    }

    // Tracks virtual display composed frame count for Layer-1 blanking safety.
    void setVirtualFramesDelivered(uint64_t frames) noexcept override {
        virtualFramesDelivered_.store(frames, std::memory_order_release);
    }

    // Resolves an opaque `disp:<hash>` ID back to a Linux output name (e.g. "DP-1").
    std::optional<std::string> resolveOutputName(std::string_view opaqueDisplayId) const;

  private:
    std::vector<JournalDisplayOutput> queryCurrentOutputs() const;
    bool recoverLocked(std::string& errorDetail);
    // The displays are as they were again, or still: the next start has nothing to put back.
    void markCleanLocked();
    static bool isPidAlive(uint64_t pid) noexcept;
    static bool applyDisableOutput(LinuxCompositor compositor, const JournalDisplayOutput& out);
    static bool applyRestoreOutput(LinuxCompositor compositor, const JournalDisplayOutput& out);

    std::shared_ptr<LinuxVirtualDisplayPort> vdisplay_;
    mutable TrackedMutex mtx_{"linux.display.topology"};
    JournalFile<DisplayTopologyJournal> journalFile_;
    bool isRecovered_ = false; // what an earlier run had left is known, and put back
    DisplayTopologyJournal savedJournal_{};
    LinuxCompositor blankedCompositor_ = LinuxCompositor::Unknown;
    std::atomic<bool> physicalBlanked_{false};
    std::atomic<uint64_t> virtualFramesDelivered_{0ULL};
};

} // namespace satellite::screen::linuxos
