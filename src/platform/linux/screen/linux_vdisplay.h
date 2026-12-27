// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux compositor-native IVirtualDisplayPort implementing:
//   - KDE KWin: org.kde.KWin.ScreenCast StreamVirtualOutput -> PipeWire node
//   - GNOME Mutter: org.gnome.Mutter.ScreenCast CreateSession + RecordVirtual -> PipeWire node
//   - Hyprland: Unix socket IPC output create headless / keyword monitor / output remove
//   - Sway: $SWAYSOCK i3-ipc binary framing create_output / mode / unplug
//   - Headless gamescope: LinuxGamescopeHost fallback
// Zero hard link-time dependencies (runtime dlopen for libdbus-1.so.3).
#pragma once

#include "core/screen/linux_vdisplay_policy.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "platform/linux/screen/dbus_runtime.h"
#include "platform/linux/screen/linux_gamescope_host.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen::linuxos {

// Pure protocol framing & command builders (unit-tested on Linux without a live compositor).
std::string formatLinuxDisplayId(std::string_view outputName);
std::vector<std::string> buildHyprlandCreateCommands(std::string_view outputName, uint32_t width,
                                                     uint32_t height, uint32_t refreshHz,
                                                     bool hdr10);
std::string buildHyprlandRemoveCommand(std::string_view outputName);
std::vector<uint8_t> encodeSwayIpcMessage(uint32_t msgType, std::string_view payload);
bool decodeSwayIpcHeader(std::span<const uint8_t> header, uint32_t& outLen,
                         uint32_t& outType) noexcept;
std::optional<std::string> parseSwayCreatedHeadlessOutput(std::string_view outputsBeforeJson,
                                                          std::string_view outputsAfterJson);

// Low-level compositor IPC helpers shared with LinuxDisplayTopologyPort.
bool sendHyprlandCommand(std::string_view command, std::string& outReply, int timeoutMs = 1500);
bool sendSwayIpc(uint32_t msgType, std::string_view payload, std::string& outReply,
                 int timeoutMs = 1500);

inline constexpr uint32_t SWAY_IPC_RUN_COMMAND = 0U;
inline constexpr uint32_t SWAY_IPC_GET_OUTPUTS = 3U;

class LinuxVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    LinuxVirtualDisplayPort() = default;
    ~LinuxVirtualDisplayPort() override;
    LinuxVirtualDisplayPort(const LinuxVirtualDisplayPort&) = delete;
    LinuxVirtualDisplayPort& operator=(const LinuxVirtualDisplayPort&) = delete;

    VirtualDisplayDriverInfo probeDriver() override;
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override;
    void stopVirtualDisplay() override;
    VirtualDisplayState currentState() const override;

    // Detailed probe used by LinuxPicturePort and LinuxDisplayTopologyPort.
    LinuxVirtualDisplayDecision probeDecision(uint8_t clientIdentitySlot = 1U) const;

    // When KWin or Mutter virtual output is active, returns the PipeWire node ID
    // (0 when using Hyprland/Sway/Gamescope).
    uint32_t activePipeWireNodeId() const noexcept {
        return activePipeWireNodeId_.load(std::memory_order_acquire);
    }

    // Active compositor output name (e.g. "SAT-VD-1", "HEADLESS-1", "Satellite").
    std::string activeOutputName() const;

  private:
    LinuxCompositorProbe gatherEnvironmentProbe() const;

    bool startHyprlandLocked(const LinuxVirtualDisplayDecision& decision,
                             const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    bool startSwayLocked(const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    bool startKWinLocked(const LinuxVirtualDisplayDecision& decision,
                         const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    bool startMutterLocked(const LinuxVirtualDisplayDecision& decision,
                           const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    bool startGamescopeLocked(const LinuxVirtualDisplayDecision& decision,
                              const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    void stopActiveLocked();

    mutable TrackedMutex mtx_{"linux.vdisplay"};
    VirtualDisplayState state_{};
    LinuxVDisplayBackend activeBackend_ = LinuxVDisplayBackend::None;
    std::string activeOutputName_;
    std::atomic<uint32_t> activePipeWireNodeId_{0U};

    // Active D-Bus virtual stream ownership (KWin/Mutter auto-destroy when closed).
    DbusPrivateConnection dbus_;
    std::string dbusStreamPath_;
    std::string dbusSessionPath_;

    // Active headless gamescope fallback host.
    LinuxGamescopeHost gamescope_;
};

} // namespace satellite::screen::linuxos
