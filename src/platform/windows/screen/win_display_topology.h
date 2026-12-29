// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows IDisplayTopologyPort implementation (SAT-P0-2 & P1-4 hardened):
//   - Multi-monitor enumeration (win_display_enum) + lock-free rect table publishing
//   - Session-1 SetDisplayConfig (no Session-0 broker calls)
//   - Preserves ALL active virtual displays when blanking physical monitors
//   - Strips virtual display paths from the persisted restore journal
//   - Verifies QueryDisplayConfig activePhysicalCount > 0 before clearing blanked/dirty
//   - Uses SDC_TOPOLOGY_EXTEND when restoring while virtual displays remain active
//   - Layer-4 global Ctrl+Alt+Shift+R emergency restore hotkey (RegisterHotKey)
#pragma once

#ifdef _WIN32

#include "core/screen/display_topology_journal.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::win {

class WindowsDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit WindowsDisplayTopologyPort(std::shared_ptr<WinVirtualDisplayPool> vdisplay = nullptr);
    ~WindowsDisplayTopologyPort() override;
    WindowsDisplayTopologyPort(const WindowsDisplayTopologyPort&) = delete;
    WindowsDisplayTopologyPort& operator=(const WindowsDisplayTopologyPort&) = delete;

    std::vector<DisplayDescriptor> listDisplays() override;
    bool supportsBlankingPhysical() const noexcept override { return true; }
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override;
    bool blankPhysicalMonitorsList(const std::vector<std::string>& activeVirtualDisplayIds,
                                   std::string& errorDetail) override;
    bool restorePhysicalMonitors(std::string& errorDetail) override;
    bool restorePhysicalMonitorsEx(std::string& errorDetail,
                                   bool keepActiveVirtualDisplays) override;
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override;
    bool physicalMonitorsBlanked() const noexcept override {
        return physicalBlanked_.load(std::memory_order_acquire);
    }

    void setEmergencyRestoreCallback(std::function<void()> callback);

    void setVirtualFramesDelivered(uint64_t frames) noexcept override {
        virtualFramesDelivered_.store(frames, std::memory_order_release);
    }

    bool hotkeyRegistered() const noexcept {
        return hotkeyRegistered_.load(std::memory_order_acquire);
    }

  private:
    void startRestoreHotkeyWatcher();
    void stopRestoreHotkeyWatcher() noexcept;
    void hotkeyThreadLoop();
    void handleEmergencyHotkey();

    static std::wstring userJournalPath();
    static std::string currentBootId();
    static bool isPidAlive(uint64_t pid) noexcept;
    static bool atomicWriteFile(const std::wstring& path, const std::string& data);
    static bool readFileToString(const std::wstring& path, std::string& outData);
    static size_t countActivePhysicalDisplays();
    static bool captureDisplayConfig(DisplayTopologyJournal& outJournal, bool stripVirtualPaths,
                                     std::string& errorDetail);
    static bool replayDisplayConfig(const DisplayTopologyJournal& journal,
                                    bool keepActiveVirtualDisplays, std::string& errorDetail);

    std::shared_ptr<WinVirtualDisplayPool> vdisplay_;
    mutable TrackedMutex mtx_{"win.display.topology"};
    DisplayTopologyJournal savedJournal_{};
    std::atomic<bool> physicalBlanked_{false};
    std::atomic<uint64_t> virtualFramesDelivered_{0ULL};

    mutable TrackedMutex cbMtx_{"win.display.hotkey_cb"};
    std::function<void()> emergencyRestoreCb_;

    std::thread hotkeyThread_;
    std::atomic<DWORD> hotkeyThreadId_{0U};
    std::atomic<bool> hotkeyStop_{false};
    std::atomic<bool> hotkeyRegistered_{false};
    UniqueHandle hotkeyReadyEvent_;
};

} // namespace satellite::screen::win

#endif
