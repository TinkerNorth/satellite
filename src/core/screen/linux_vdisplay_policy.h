// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Linux compositor detection (kwin, mutter, hyprland, sway, gamescope,
// portal), virtual output capability selection, and PipeWire null-sink audio
// strategy policy. Zero Linux headers: tested on every CI platform.
#pragma once

#include "core/screen/display_strategy_policy.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace satellite::screen {

inline constexpr uint32_t LINUX_PW_VIRTUAL_SINK_QUANTUM = 240U; // 5.0 ms @ 48 kHz
inline constexpr double LINUX_PW_VIRTUAL_SINK_PERIOD_MS = 5.0;

enum class LinuxCompositor : uint8_t {
    Unknown = 0,
    KWin = 1,
    Mutter = 2,
    Hyprland = 3,
    Sway = 4,
    Gamescope = 5,
    X11 = 6,
};

enum class LinuxVDisplayBackend : uint8_t {
    None = 0,
    KWinScreenCast = 1,
    MutterScreenCast = 2,
    HyprlandHeadless = 3,
    SwayHeadless = 4,
    GamescopeHeadless = 5,
    PortalVirtual = 6,
};

const char* linuxCompositorName(LinuxCompositor compositor) noexcept;
const char* linuxVDisplayBackendName(LinuxVDisplayBackend backend) noexcept;

struct LinuxCompositorProbe {
    std::string xdgCurrentDesktop;
    std::string xdgSessionType;
    std::string waylandDisplay;
    std::string hyprlandInstanceSignature;
    std::string swaySock;

    uint32_t kwinVersionMajor = 0U;
    uint32_t kwinVersionMinor = 0U;
    bool kwinHdrSupported = false;
    uint32_t mutterVersionMajor = 0U;

    bool kwinScreenCastAvailable = false;
    bool mutterScreenCastAvailable = false;
    bool portalVirtualSupported = false;
    bool extImageCopyCaptureSupported = false;
    bool gamescopeAvailable = false;
    bool gamescopeHdrSupported = false;
    bool gamescopePipeWireNodeAvailable = false;
    bool wantGamescopeForApp = false;
};

struct LinuxVirtualDisplayDecision {
    LinuxCompositor compositor = LinuxCompositor::Unknown;
    LinuxVDisplayBackend backend = LinuxVDisplayBackend::None;
    VirtualDisplayDriverId driverId = VirtualDisplayDriverId::None;
    bool available = false;
    bool hdr10Supported = false;
    bool blankPhysicalSupported = false;
    bool preferExtImageCopyCapture = false;
    bool captureExistingGamescope = false;
    uint32_t maxRefreshHz = 60U;
    std::string virtualOutputName;
};

struct LinuxAudioStrategyDecision {
    SoundStrategy active = SoundStrategy::LoopbackShared;
    bool createPipeWireNullSink = false;
    uint32_t forceQuantumFrames = LINUX_PW_VIRTUAL_SINK_QUANTUM;
    double periodMs = LINUX_PW_VIRTUAL_SINK_PERIOD_MS;
};

LinuxCompositor detectLinuxCompositor(const LinuxCompositorProbe& probe) noexcept;

LinuxVirtualDisplayDecision selectLinuxVirtualDisplay(const LinuxCompositorProbe& probe,
                                                      uint8_t clientIdentitySlot = 1U);

LinuxAudioStrategyDecision selectLinuxAudioStrategy(SoundStrategy configured,
                                                    bool pipeWireReachable,
                                                    bool pulseReachable) noexcept;

} // namespace satellite::screen
