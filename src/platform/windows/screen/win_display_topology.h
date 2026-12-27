// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows IDisplayTopologyPort implementation uniting:
//   - Multi-monitor enumeration (win_display_enum)
//   - Layer-1 zero-black-screen blanking guard
//   - Layer-2 atomic on-disk display_topology_journal.json + startup crash recovery
//   - Layer-3 delegation to LocalSystem SatelliteVDisplayBroker when available
//   - Layer-4 global Ctrl+Alt+Shift+R emergency restore hotkey (RegisterHotKey)
#pragma once

#ifdef _WIN32

#include "core/screen/display_topology_journal.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/vdisplay_broker_client.h"
#include "platform/windows/screen/win_com.h"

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
    explicit WindowsDisplayTopologyPort(
        std::shared_ptr<WindowsVirtualDisplayPort> vdisplay = nullptr);
    ~WindowsDisplayTopologyPort() override;
    WindowsDisplayTopologyPort(const WindowsDisplayTopologyPort&) = delete;
    WindowsDisplayTopologyPort& operator=(const WindowsDisplayTopologyPort&) = delete;

    std::vector<DisplayDescriptor> listDisplays() override;
    bool supportsBlankingPhysical() const noexcept override { return true; }
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override;
    bool restorePhysicalMonitors(std::string& errorDetail) override;
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override;
    bool physicalMonitorsBlanked() const noexcept override {
        return physicalBlanked_.load(std::memory_order_acquire);
    }

    // Invoked on emergency Ctrl+Alt+Shift+R restore hotkey press so the host
    // can also restore audio and notify tray / dashboard.
    void setEmergencyRestoreCallback(std::function<void()> callback);

    // Records virtual display frame delivery count for Layer-1 safety enforcement.
    void setVirtualFramesDelivered(uint64_t frames) noexcept {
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
    static bool captureDisplayConfig(DisplayTopologyJournal& outJournal, std::string& errorDetail);
    static bool replayDisplayConfig(const DisplayTopologyJournal& journal,
                                    std::string& errorDetail);

    std::shared_ptr<WindowsVirtualDisplayPort> vdisplay_;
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
