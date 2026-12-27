// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_vdisplay_policy.h"

#include "core/screen/vdisplay_mode_policy.h"

namespace satellite::screen {

namespace {

char lowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool containsCi(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0U; i + needle.size() <= haystack.size(); ++i) {
        bool eq = true;
        for (size_t j = 0U; j < needle.size(); ++j) {
            if (lowerAscii(haystack[i + j]) != lowerAscii(needle[j])) {
                eq = false;
                break;
            }
        }
        if (eq) return true;
    }
    return false;
}

} // namespace

const char* linuxCompositorName(LinuxCompositor compositor) noexcept {
    switch (compositor) {
    case LinuxCompositor::Unknown:
        return "unknown";
    case LinuxCompositor::KWin:
        return "kwin";
    case LinuxCompositor::Mutter:
        return "mutter";
    case LinuxCompositor::Hyprland:
        return "hyprland";
    case LinuxCompositor::Sway:
        return "sway";
    case LinuxCompositor::Gamescope:
        return "gamescope";
    case LinuxCompositor::X11:
        return "x11";
    }
    return "unknown";
}

const char* linuxVDisplayBackendName(LinuxVDisplayBackend backend) noexcept {
    switch (backend) {
    case LinuxVDisplayBackend::None:
        return "none";
    case LinuxVDisplayBackend::KWinScreenCast:
        return "kwin";
    case LinuxVDisplayBackend::MutterScreenCast:
        return "mutter";
    case LinuxVDisplayBackend::HyprlandHeadless:
        return "hyprland";
    case LinuxVDisplayBackend::SwayHeadless:
        return "sway";
    case LinuxVDisplayBackend::GamescopeHeadless:
        return "gamescope";
    case LinuxVDisplayBackend::PortalVirtual:
        return "portal";
    }
    return "none";
}

LinuxCompositor detectLinuxCompositor(const LinuxCompositorProbe& probe) noexcept {
    if (!probe.hyprlandInstanceSignature.empty() ||
        containsCi(probe.xdgCurrentDesktop, "hyprland")) {
        return LinuxCompositor::Hyprland;
    }
    if (!probe.swaySock.empty() || containsCi(probe.xdgCurrentDesktop, "sway")) {
        return LinuxCompositor::Sway;
    }
    if (containsCi(probe.xdgCurrentDesktop, "gamescope")) return LinuxCompositor::Gamescope;
    if (containsCi(probe.xdgCurrentDesktop, "kde") ||
        containsCi(probe.xdgCurrentDesktop, "plasma") ||
        containsCi(probe.xdgCurrentDesktop, "kwin")) {
        return LinuxCompositor::KWin;
    }
    if (containsCi(probe.xdgCurrentDesktop, "gnome") ||
        containsCi(probe.xdgCurrentDesktop, "ubuntu") ||
        containsCi(probe.xdgCurrentDesktop, "mutter")) {
        return LinuxCompositor::Mutter;
    }
    if (probe.xdgSessionType == "x11" && probe.waylandDisplay.empty()) {
        return LinuxCompositor::X11;
    }
    if (probe.waylandDisplay.empty() && probe.gamescopeAvailable) {
        return LinuxCompositor::Gamescope;
    }
    return LinuxCompositor::Unknown;
}

// Resolves the Gamescope virtual-display policy, distinguishing an active
// Gaming Mode session (where capturing the existing PipeWire node is required)
// from a truly headless server that can spawn `gamescope --headless`.
LinuxVirtualDisplayDecision selectGamescopeVirtualDisplay(const LinuxCompositorProbe& probe,
                                                          LinuxVirtualDisplayDecision out) {
    const bool inActiveGamescope =
        containsCi(probe.xdgCurrentDesktop, "gamescope") || !probe.waylandDisplay.empty();
    if (inActiveGamescope) {
        out.captureExistingGamescope = true;
        out.driverId = VirtualDisplayDriverId::Gamescope;
        if (probe.gamescopePipeWireNodeAvailable) {
            out.backend = LinuxVDisplayBackend::GamescopeHeadless;
            out.available = true;
            out.hdr10Supported = probe.gamescopeHdrSupported;
            out.blankPhysicalSupported = false;
            out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
            out.virtualOutputName = "gamescope";
        } else {
            out.backend = LinuxVDisplayBackend::None;
            out.available = false;
        }
        return out;
    }
    if (probe.gamescopeAvailable) {
        out.backend = LinuxVDisplayBackend::GamescopeHeadless;
        out.driverId = VirtualDisplayDriverId::Gamescope;
        out.available = true;
        out.hdr10Supported = probe.gamescopeHdrSupported;
        out.blankPhysicalSupported = false;
        out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
        out.virtualOutputName = "Satellite-Gamescope";
    }
    return out;
}

LinuxVirtualDisplayDecision selectLinuxVirtualDisplay(const LinuxCompositorProbe& probe,
                                                      uint8_t clientIdentitySlot) {
    LinuxVirtualDisplayDecision out;
    out.compositor = detectLinuxCompositor(probe);
    const uint8_t slot = clientIdentitySlot > 0U ? clientIdentitySlot : 1U;

    // App-launched isolated sessions prefer headless gamescope when available so the
    // title runs in an isolated Wayland session with exact mode and HDR control.
    if (probe.wantGamescopeForApp && probe.gamescopeAvailable) {
        out.backend = LinuxVDisplayBackend::GamescopeHeadless;
        out.driverId = VirtualDisplayDriverId::Gamescope;
        out.available = true;
        out.hdr10Supported = probe.gamescopeHdrSupported;
        out.blankPhysicalSupported = false;
        out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
        out.virtualOutputName = "Satellite-Gamescope";
        return out;
    }

    // Pick the native virtual-display backend and capability ceiling for the active
    // compositor according to D-95's Linux support matrix.
    switch (out.compositor) {
    case LinuxCompositor::Hyprland:
        // Hyprland supports native headless outputs with HDR10 and high refresh rates.
        out.backend = LinuxVDisplayBackend::HyprlandHeadless;
        out.driverId = VirtualDisplayDriverId::Hyprland;
        out.available = !probe.hyprlandInstanceSignature.empty();
        out.hdr10Supported = out.available;
        out.blankPhysicalSupported = out.available;
        out.preferExtImageCopyCapture = probe.extImageCopyCaptureSupported;
        out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
        out.virtualOutputName = "SAT-VD-" + std::to_string(slot);
        return out;

    case LinuxCompositor::Sway:
        // Sway headless outputs support custom high-refresh modes (SDR only).
        out.backend = LinuxVDisplayBackend::SwayHeadless;
        out.driverId = VirtualDisplayDriverId::Sway;
        out.available = !probe.swaySock.empty();
        out.hdr10Supported = false;
        out.blankPhysicalSupported = out.available;
        out.preferExtImageCopyCapture = probe.extImageCopyCaptureSupported;
        out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
        out.virtualOutputName = "HEADLESS-" + std::to_string(slot);
        return out;

    case LinuxCompositor::KWin:
        // KDE KWin exposes virtual outputs via org.kde.KWin.ScreenCast2 or the XDG portal;
        // refresh ceiling scales with the KWin major/minor version, and Plasma 6.2+ supports HDR10.
        if (probe.kwinScreenCastAvailable || probe.portalVirtualSupported) {
            out.backend = probe.kwinScreenCastAvailable ? LinuxVDisplayBackend::KWinScreenCast
                                                        : LinuxVDisplayBackend::PortalVirtual;
            out.driverId = VirtualDisplayDriverId::KWin;
            out.available = true;
            out.hdr10Supported = probe.kwinHdrSupported;
            out.blankPhysicalSupported = true;
            out.preferExtImageCopyCapture = probe.extImageCopyCaptureSupported;
            out.maxRefreshHz = computeVirtualRefreshCeilingHz(
                HostPlatform::Linux, VirtualDisplayDriverId::KWin, 1080U, 0U,
                probe.kwinVersionMajor, probe.kwinVersionMinor);
            out.virtualOutputName = "Satellite";
        }
        return out;

    case LinuxCompositor::Mutter:
        // GNOME Mutter virtual outputs are currently capped at 8-bit SDR / 60 Hz.
        if (probe.mutterScreenCastAvailable || probe.portalVirtualSupported) {
            out.backend = probe.mutterScreenCastAvailable ? LinuxVDisplayBackend::MutterScreenCast
                                                          : LinuxVDisplayBackend::PortalVirtual;
            out.driverId = VirtualDisplayDriverId::Mutter;
            out.available = true;
            out.hdr10Supported = false; // Mutter virtual outputs are 8-bit SDR
            out.blankPhysicalSupported = true;
            out.preferExtImageCopyCapture = false;
            out.maxRefreshHz = VDISPLAY_LINUX_MUTTER_HZ;
            out.virtualOutputName = "Satellite";
        }
        return out;

    case LinuxCompositor::Gamescope:
        return selectGamescopeVirtualDisplay(probe, std::move(out));

    case LinuxCompositor::X11:
        // Legacy X11 desktops have no native virtual monitor API; fall back to headless gamescope.
        if (probe.gamescopeAvailable) {
            out.backend = LinuxVDisplayBackend::GamescopeHeadless;
            out.driverId = VirtualDisplayDriverId::Gamescope;
            out.available = true;
            out.hdr10Supported = probe.gamescopeHdrSupported;
            out.blankPhysicalSupported = true;
            out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
            out.virtualOutputName = "Satellite-Gamescope";
        }
        return out;

    case LinuxCompositor::Unknown:
        // Generic Wayland compositors fall back to XDG Portal virtual source or gamescope.
        if (probe.portalVirtualSupported) {
            out.backend = LinuxVDisplayBackend::PortalVirtual;
            out.driverId = VirtualDisplayDriverId::None;
            out.available = true;
            out.maxRefreshHz = VDISPLAY_LINUX_KWIN_LEGACY_HZ;
            out.virtualOutputName = "Satellite";
        } else if (probe.gamescopeAvailable) {
            out.backend = LinuxVDisplayBackend::GamescopeHeadless;
            out.driverId = VirtualDisplayDriverId::Gamescope;
            out.available = true;
            out.hdr10Supported = probe.gamescopeHdrSupported;
            out.maxRefreshHz = VDISPLAY_LINUX_HIGH_HZ;
            out.virtualOutputName = "Satellite-Gamescope";
        }
        return out;
    }

    return out;
}

LinuxAudioStrategyDecision selectLinuxAudioStrategy(SoundStrategy configured,
                                                    bool pipeWireReachable,
                                                    bool pulseReachable) noexcept {
    LinuxAudioStrategyDecision out;
    out.forceQuantumFrames = LINUX_PW_VIRTUAL_SINK_QUANTUM;
    out.periodMs = LINUX_PW_VIRTUAL_SINK_PERIOD_MS;

    if ((configured == SoundStrategy::Auto || configured == SoundStrategy::VirtualSink) &&
        pipeWireReachable) {
        out.active = SoundStrategy::VirtualSink;
        out.createPipeWireNullSink = true;
        return out;
    }

    if (pipeWireReachable || pulseReachable) {
        out.active = SoundStrategy::LoopbackShared;
        out.createPipeWireNullSink = false;
        return out;
    }

    out.active = SoundStrategy::LoopbackShared;
    out.createPipeWireNullSink = false;
    return out;
}

} // namespace satellite::screen
