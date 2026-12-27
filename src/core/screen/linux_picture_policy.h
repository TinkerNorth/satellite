// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure decision policy for Linux screen capture, multi-GPU + software video
// encoder selection, Fedora patent-stripped Mesa detection, and Linux sound
// backend selection. Portable (std-only) so every CI lane tests it.
#pragma once

#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"
#include "core/screen/stream_params.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

enum class LinuxCaptureBackend : uint8_t {
    None,
    WaylandPortalPipeWire,
    X11Shm,
};

const char* linuxCaptureBackendName(LinuxCaptureBackend backend) noexcept;

struct LinuxSessionProbe {
    std::string sessionType; // XDG_SESSION_TYPE ("wayland", "x11", "tty", "")
    bool hasWaylandDisplay = false;
    bool hasX11Display = false;
    bool portalAvailable = false;
    bool pipeWireAvailable = false;
    bool hasRestoreToken = false;
    bool interactiveAllowed = false;
    bool x11Available = false;
    bool hasDisplayOutput = false;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t displayRefreshHz = 0;
};

struct LinuxCaptureDecision {
    LinuxCaptureBackend backend = LinuxCaptureBackend::None;
    PictureReason reason = PictureReason::NoDisplay;
    std::string detail;
    bool needsInteractiveConsent = false;
    bool canPromptInteractive = false;
};

enum class LinuxEncoderKind : uint8_t {
    None,
    Nvenc,
    Vaapi,
    VulkanVideo,
    OpenH264,
};

const char* linuxEncoderKindName(LinuxEncoderKind kind) noexcept;

struct LinuxRenderNodeProbe {
    std::string devicePath; // e.g. /dev/dri/renderD128
    std::string gpuName;
    std::string driverVendor; // VA-API vendor string
    uint32_t vendorId = 0;    // PCI vendor: 0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel
    bool matchesCaptureGpu = false;
    bool vaapiDriverLoaded = false;
    bool vaapiHasH264Encode = false;
    bool vaapiHasHevcEncode = false;
    bool vaapiHasHevcMain10Encode = false;
    bool vaapiHasAv1Encode = false;
    bool vaapiHasLowPowerH264 = false;
    bool vaapiHasLowPowerHevc = false;
    bool vaapiHasDecodeOrVpp = false;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
};

struct LinuxEncoderInventory {
    bool nvencAvailable = false;
    std::string nvencGpuName;
    bool nvencH264 = false;
    bool nvencHevc = false;
    bool nvencHdr10 = false;
    uint32_t nvencMaxWidth = 0;
    uint32_t nvencMaxHeight = 0;
    bool nvencMatchesCaptureGpu = false;

    std::vector<LinuxRenderNodeProbe> vaapiNodes;

    bool vulkanVideoAvailable = false;
    std::string vulkanGpuName;
    bool vulkanH264 = false;
    bool vulkanHevc = false;
    uint32_t vulkanMaxWidth = 0;
    uint32_t vulkanMaxHeight = 0;
    bool vulkanMatchesCaptureGpu = false;

    bool openH264Available = false;
    uint32_t openH264MaxWidth = 3840;
    uint32_t openH264MaxHeight = 2160;
};

struct LinuxEncoderDecision {
    LinuxEncoderKind kind = LinuxEncoderKind::None;
    PictureReason reason = PictureReason::NoEncoder;
    bool isSoftware = false;
    bool fedoraStockMesaDetected = false;
    std::string selectedDevicePath; // for VA-API renderD* node
    std::string encoderName;
    std::string detail; // calm software notice or failure reason
    uint8_t encoderCount = 0;
    std::array<HostEncoder, HostScreen::MAX_ENCODERS> encoders{};
    bool hdr10Supported = false;
    uint32_t maxReferenceDistance = 1;
};

struct LinuxPictureDecision {
    LinuxCaptureDecision capture;
    LinuxEncoderDecision encoder;
    PictureSupport support;
};

enum class LinuxSoundBackend : uint8_t {
    None,
    PipeWire,
    PulseAudio,
};

const char* linuxSoundBackendName(LinuxSoundBackend backend) noexcept;

struct LinuxSoundProbe {
    bool pipeWireLibAvailable = false;
    bool pipeWireDaemonReachable = false;
    bool pipeWireHasOutputSink = false;
    std::string pipeWireOutputName;

    bool pulseLibAvailable = false;
    bool pulseDaemonReachable = false;
    bool pulseHasOutputSink = false;
    std::string pulseOutputName;
};

struct LinuxSoundDecision {
    LinuxSoundBackend backend = LinuxSoundBackend::None;
    SoundSupport support;
};

// Detects patent-stripped Mesa VA-API drivers (such as stock Fedora mesa-va-drivers)
// where Mesa initializes cleanly with decode/VPP entrypoints but exposes zero
// H.264/HEVC encode entrypoints.
bool isStockMesaWithoutEncodeCodecs(const LinuxRenderNodeProbe& node) noexcept;

// Selects the capture backend without ever triggering interactive prompts unless
// `probe.interactiveAllowed` is explicitly true.
LinuxCaptureDecision selectLinuxCapture(const LinuxSessionProbe& probe);

// Selects the video encoder across the full Linux cascade:
//   NVENC -> VA-API (multi-GPU renderD* matching capture GPU first) ->
//   Vulkan Video -> Software OpenH264 (with calm notice & Fedora stock-Mesa hint).
LinuxEncoderDecision selectLinuxEncoder(const LinuxEncoderInventory& inventory);

// Combines encoder and capture decisions in PictureReason priority order
// (NoEncoder before NoDisplay / NotPermitted / GraphicsFailed).
LinuxPictureDecision evaluateLinuxPictureSupport(const LinuxSessionProbe& session,
                                                 const LinuxEncoderInventory& encoders);

// Selects PipeWire (preferred) or PulseAudio fallback for system audio capture.
LinuxSoundDecision selectLinuxSound(const LinuxSoundProbe& probe);

} // namespace satellite::screen
