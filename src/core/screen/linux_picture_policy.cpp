// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_picture_policy.h"

#include <algorithm>
#include <cctype>

namespace satellite::screen {

namespace {

constexpr uint32_t DEFAULT_HW_MAX_WIDTH = 4096;
constexpr uint32_t DEFAULT_HW_MAX_HEIGHT = 2160;
constexpr uint32_t DEFAULT_SW_MAX_WIDTH = 3840;
constexpr uint32_t DEFAULT_SW_MAX_HEIGHT = 2160;
constexpr uint32_t DEFAULT_DISPLAY_WIDTH = 1920;
constexpr uint32_t DEFAULT_DISPLAY_HEIGHT = 1080;
constexpr uint32_t DEFAULT_DISPLAY_REFRESH_HZ = 60;

constexpr const char* WAYLAND_CONSENT_DETAIL =
    "Satellite needs permission to capture this PC's screen.";
constexpr const char* WAYLAND_SERVICE_MISSING_DETAIL =
    "The desktop screen-capture service isn't running. Install xdg-desktop-portal and PipeWire, "
    "then check again.";
constexpr const char* X11_UNAVAILABLE_DETAIL =
    "The X11 screen-capture libraries couldn't be loaded. Check your graphics setup, then check "
    "again.";
constexpr const char* NO_DISPLAY_DETAIL = "No display is on. Turn on a display, or connect one.";
constexpr const char* SOFTWARE_GENERAL_DETAIL =
    "Using software encoding because no hardware encoder was found. CPU use is higher and frame "
    "rate may be lower.";
constexpr const char* SOFTWARE_FEDORA_MESA_DETAIL =
    "Using software encoding. This PC's graphics driver doesn't include hardware encoding codecs. "
    "Install your distribution's hardware codec package or a driver with Vulkan Video, then check "
    "again.";
constexpr const char* NO_ENCODER_FEDORA_MESA_DETAIL =
    "This PC's graphics driver doesn't include hardware encoding codecs and libopenh264 was not "
    "found. Install your distribution's hardware codec package or openh264, then check again.";
constexpr const char* NO_ENCODER_GENERAL_DETAIL =
    "No hardware video encoder or libopenh264 software encoder was found on this PC.";

std::string toLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

char lowerAsciiChar(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); i++) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); j++) {
            if (lowerAsciiChar(haystack[i + j]) != lowerAsciiChar(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

uint32_t evenOrDefault(uint32_t value, uint32_t fallback) noexcept {
    const uint32_t chosen = value >= 64 ? value : fallback;
    return chosen - (chosen % 2U);
}

std::string formatHardwareEncoderName(std::string_view gpuName, std::string_view backendLabel) {
    if (gpuName.empty()) return std::string(backendLabel);
    return std::string(gpuName) + " (" + std::string(backendLabel) + ")";
}

void addCodecEntries(LinuxEncoderDecision& out, bool hasHevc, bool hasH264, uint32_t maxW,
                     uint32_t maxH, bool hevcHdr10 = false) noexcept {
    const uint32_t w = evenOrDefault(maxW, DEFAULT_HW_MAX_WIDTH);
    const uint32_t h = evenOrDefault(maxH, DEFAULT_HW_MAX_HEIGHT);
    out.encoderCount = 0;
    if (hasHevc && out.encoderCount < HostScreen::MAX_ENCODERS) {
        out.encoders[out.encoderCount++] = {VideoCodec::Hevc, w, h, hevcHdr10};
    }
    if (hasH264 && out.encoderCount < HostScreen::MAX_ENCODERS) {
        out.encoders[out.encoderCount++] = {VideoCodec::H264, w, h, false};
    }
    out.hdr10Supported = hasHevc && hevcHdr10;
}

int scoreVaapiNode(const LinuxRenderNodeProbe& node) noexcept {
    if (!node.vaapiDriverLoaded) return -1;
    if (!node.vaapiHasH264Encode && !node.vaapiHasHevcEncode) return -1;
    int score = 0;
    if (node.matchesCaptureGpu) score += 1000;
    if (node.vaapiHasHevcEncode) score += 100;
    if (node.vaapiHasH264Encode) score += 50;
    if (node.vaapiHasLowPowerH264 || node.vaapiHasLowPowerHevc) score += 20;
    if (node.maxWidth >= 3840) score += 10;
    return score;
}

} // namespace

const char* linuxCaptureBackendName(LinuxCaptureBackend backend) noexcept {
    switch (backend) {
    case LinuxCaptureBackend::None:
        return "none";
    case LinuxCaptureBackend::WaylandPortalPipeWire:
        return "waylandPortalPipeWire";
    case LinuxCaptureBackend::X11Shm:
        return "x11Shm";
    }
    return "none";
}

const char* linuxEncoderKindName(LinuxEncoderKind kind) noexcept {
    switch (kind) {
    case LinuxEncoderKind::None:
        return "none";
    case LinuxEncoderKind::Nvenc:
        return "nvenc";
    case LinuxEncoderKind::Vaapi:
        return "vaapi";
    case LinuxEncoderKind::VulkanVideo:
        return "vulkanVideo";
    case LinuxEncoderKind::OpenH264:
        return "openh264";
    }
    return "none";
}

const char* linuxSoundBackendName(LinuxSoundBackend backend) noexcept {
    switch (backend) {
    case LinuxSoundBackend::None:
        return "none";
    case LinuxSoundBackend::PipeWire:
        return "pipewire";
    case LinuxSoundBackend::PulseAudio:
        return "pulseaudio";
    }
    return "none";
}

bool isStockMesaWithoutEncodeCodecs(const LinuxRenderNodeProbe& node) noexcept {
    if (!node.vaapiDriverLoaded) return false;
    if (node.vaapiHasH264Encode || node.vaapiHasHevcEncode) return false;
    const bool isMesa = containsIgnoreCase(node.driverVendor, "mesa") ||
                        containsIgnoreCase(node.driverVendor, "gallium") ||
                        containsIgnoreCase(node.driverVendor, "radeonsi");
    return isMesa && node.vaapiHasDecodeOrVpp;
}

LinuxCaptureDecision selectLinuxCapture(const LinuxSessionProbe& probe) {
    LinuxCaptureDecision out;
    const std::string sessionLower = toLowerAscii(probe.sessionType);
    const bool isExplicitWayland = sessionLower == "wayland";
    const bool isExplicitX11 = sessionLower == "x11";
    const bool preferWayland = isExplicitWayland || (!isExplicitX11 && probe.hasWaylandDisplay);

    if (preferWayland) {
        if (!probe.portalAvailable || !probe.pipeWireAvailable) {
            out.backend = LinuxCaptureBackend::None;
            out.reason = PictureReason::GraphicsFailed;
            out.detail = WAYLAND_SERVICE_MISSING_DETAIL;
            return out;
        }
        out.backend = LinuxCaptureBackend::WaylandPortalPipeWire;
        out.canPromptInteractive = true;
        if (!probe.hasRestoreToken && !probe.interactiveAllowed) {
            out.reason = PictureReason::NotPermitted;
            out.detail = WAYLAND_CONSENT_DETAIL;
            out.needsInteractiveConsent = true;
            return out;
        }
        out.reason = PictureReason::None;
        return out;
    }

    if (isExplicitX11 || probe.hasX11Display) {
        if (!probe.x11Available) {
            out.backend = LinuxCaptureBackend::None;
            out.reason = PictureReason::GraphicsFailed;
            out.detail = X11_UNAVAILABLE_DETAIL;
            return out;
        }
        if (!probe.hasDisplayOutput) {
            out.backend = LinuxCaptureBackend::X11Shm;
            out.reason = PictureReason::NoDisplay;
            out.detail = NO_DISPLAY_DETAIL;
            return out;
        }
        out.backend = LinuxCaptureBackend::X11Shm;
        out.reason = PictureReason::None;
        return out;
    }

    out.backend = LinuxCaptureBackend::None;
    out.reason = PictureReason::NoDisplay;
    out.detail = NO_DISPLAY_DETAIL;
    return out;
}

LinuxEncoderDecision selectLinuxEncoder(const LinuxEncoderInventory& inventory) {
    LinuxEncoderDecision out;
    for (const LinuxRenderNodeProbe& node : inventory.vaapiNodes) {
        if (isStockMesaWithoutEncodeCodecs(node)) out.fedoraStockMesaDetected = true;
    }

    // 1. NVIDIA NVENC
    if (inventory.nvencAvailable && (inventory.nvencH264 || inventory.nvencHevc)) {
        out.kind = LinuxEncoderKind::Nvenc;
        out.reason = PictureReason::None;
        out.encoderName = formatHardwareEncoderName(inventory.nvencGpuName, "NVENC");
        addCodecEntries(out, inventory.nvencHevc, inventory.nvencH264, inventory.nvencMaxWidth,
                        inventory.nvencMaxHeight, inventory.nvencHdr10);
        out.maxReferenceDistance = 1;
        return out;
    }

    // 2. VA-API across all /dev/dri/renderD* nodes (capture-GPU matched first)
    const LinuxRenderNodeProbe* bestVaapi = nullptr;
    int bestScore = -1;
    for (const LinuxRenderNodeProbe& node : inventory.vaapiNodes) {
        const int score = scoreVaapiNode(node);
        if (score > bestScore) {
            bestScore = score;
            bestVaapi = &node;
        }
    }
    if (bestVaapi != nullptr) {
        out.kind = LinuxEncoderKind::Vaapi;
        out.reason = PictureReason::None;
        out.selectedDevicePath = bestVaapi->devicePath;
        out.encoderName = formatHardwareEncoderName(bestVaapi->gpuName, "VA-API");
        addCodecEntries(out, bestVaapi->vaapiHasHevcEncode, bestVaapi->vaapiHasH264Encode,
                        bestVaapi->maxWidth, bestVaapi->maxHeight,
                        bestVaapi->vaapiHasHevcMain10Encode);
        out.maxReferenceDistance = 1;
        return out;
    }

    // 3. Vulkan Video Encode (VK_KHR_video_encode_h264 / h265)
    if (inventory.vulkanVideoAvailable && (inventory.vulkanH264 || inventory.vulkanHevc)) {
        out.kind = LinuxEncoderKind::VulkanVideo;
        out.reason = PictureReason::None;
        out.encoderName = formatHardwareEncoderName(inventory.vulkanGpuName, "Vulkan Video");
        addCodecEntries(out, inventory.vulkanHevc, inventory.vulkanH264, inventory.vulkanMaxWidth,
                        inventory.vulkanMaxHeight);
        out.maxReferenceDistance = 1;
        return out;
    }

    // 4. Software OpenH264 fallback (Ready with calm status note)
    if (inventory.openH264Available) {
        out.kind = LinuxEncoderKind::OpenH264;
        out.reason = PictureReason::None;
        out.isSoftware = true;
        out.encoderName = "Software encoding (OpenH264)";
        out.detail =
            out.fedoraStockMesaDetected ? SOFTWARE_FEDORA_MESA_DETAIL : SOFTWARE_GENERAL_DETAIL;
        const uint32_t maxW = evenOrDefault(inventory.openH264MaxWidth, DEFAULT_SW_MAX_WIDTH);
        const uint32_t maxH = evenOrDefault(inventory.openH264MaxHeight, DEFAULT_SW_MAX_HEIGHT);
        addCodecEntries(out, /*hasHevc=*/false, /*hasH264=*/true, maxW, maxH);
        out.maxReferenceDistance = 1;
        return out;
    }

    out.kind = LinuxEncoderKind::None;
    out.reason = PictureReason::NoEncoder;
    out.detail =
        out.fedoraStockMesaDetected ? NO_ENCODER_FEDORA_MESA_DETAIL : NO_ENCODER_GENERAL_DETAIL;
    return out;
}

LinuxPictureDecision evaluateLinuxPictureSupport(const LinuxSessionProbe& session,
                                                 const LinuxEncoderInventory& encoders) {
    LinuxPictureDecision out;
    out.encoder = selectLinuxEncoder(encoders);
    out.capture = selectLinuxCapture(session);

    PictureSupport& support = out.support;
    support.encoderName = out.encoder.encoderName;
    support.softwareEncoder = out.encoder.isSoftware;
    support.fedoraStockMesa = out.encoder.fedoraStockMesaDetected;
    support.canChooseScreen = out.capture.canPromptInteractive;
    support.maxReferenceDistance = out.encoder.maxReferenceDistance;
    support.hdr10Supported = out.encoder.hdr10Supported;
    support.screen.hdr10 = out.encoder.hdr10Supported;
    support.screen.encoderCount = out.encoder.encoderCount;
    support.screen.encoders = out.encoder.encoders;

    // PictureReason priority order: NotSupported (NoEncoder) before BackendUnavailable
    // (NoDisplay, NotPermitted, GraphicsFailed).
    if (out.encoder.reason != PictureReason::None) {
        support.reason = out.encoder.reason;
        support.detail = out.encoder.detail;
        return out;
    }
    if (out.capture.reason != PictureReason::None) {
        support.reason = out.capture.reason;
        support.detail = out.capture.detail;
        return out;
    }

    support.reason = PictureReason::None;
    support.detail = out.encoder.detail; // calm software-encoding notice when isSoftware
    support.screen.width = evenOrDefault(session.displayWidth, DEFAULT_DISPLAY_WIDTH);
    support.screen.height = evenOrDefault(session.displayHeight, DEFAULT_DISPLAY_HEIGHT);
    support.screen.refreshHz =
        session.displayRefreshHz > 0 ? session.displayRefreshHz : DEFAULT_DISPLAY_REFRESH_HZ;
    return out;
}

LinuxSoundDecision selectLinuxSound(const LinuxSoundProbe& probe) {
    LinuxSoundDecision out;

    const bool pwReachable = probe.pipeWireLibAvailable && probe.pipeWireDaemonReachable;
    const bool paReachable = probe.pulseLibAvailable && probe.pulseDaemonReachable;

    if (pwReachable && probe.pipeWireHasOutputSink) {
        out.backend = LinuxSoundBackend::PipeWire;
        out.support.reason = SoundReason::None;
        out.support.outputName = probe.pipeWireOutputName.empty() ? std::string("Default output")
                                                                  : probe.pipeWireOutputName;
        return out;
    }
    if (paReachable && probe.pulseHasOutputSink) {
        out.backend = LinuxSoundBackend::PulseAudio;
        out.support.reason = SoundReason::None;
        out.support.outputName =
            probe.pulseOutputName.empty() ? std::string("Default output") : probe.pulseOutputName;
        return out;
    }
    if (pwReachable || paReachable) {
        out.backend = pwReachable ? LinuxSoundBackend::PipeWire : LinuxSoundBackend::PulseAudio;
        out.support.reason = SoundReason::NoOutput;
        out.support.detail = "This PC has no sound output.";
        return out;
    }

    out.backend = LinuxSoundBackend::None;
    out.support.reason = SoundReason::CaptureFailed;
    out.support.detail = "PipeWire and PulseAudio sound servers are unavailable.";
    return out;
}

} // namespace satellite::screen
