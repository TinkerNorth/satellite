// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_mode_policy.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace satellite::screen {

namespace {

// Pre-24H2 DWM horizontal scan ceiling (~1.05 MHz): caps 4K near 462 Hz, 1440p
// near 694 Hz, and 1080p at 900 Hz to avoid DWM mode-commit rejection.
constexpr double WIN_PRE24H2_MAX_HSCAN_HZ = 1'050'000.0;
constexpr double BLANKING_OVERHEAD = 1.05;
constexpr uint32_t THIRD_PARTY_VDD_MAX_HZ = 240U;
constexpr std::array<uint32_t, 4> MAC_SUPPORTED_RATES = {60U, 120U, 144U, 240U};

uint32_t floorEven(uint32_t value) noexcept { return value >= 2U ? (value & ~1U) : 2U; }

uint32_t positiveMin(uint32_t a, uint32_t b) noexcept {
    if (a == 0U) return b;
    if (b == 0U) return a;
    return std::min(a, b);
}

uint32_t hashPairWord0(std::string_view first, std::string_view second,
                       Sha256ChunksFn sha256) noexcept {
    const Sha256ChunksFn fn = sha256 != nullptr ? sha256 : satellite::sha256Provider();
    if (fn != nullptr) {
        const std::array<std::string_view, 3> chunks = {first, std::string_view("\0", 1), second};
        const std::array<uint8_t, 32> digest = fn(chunks);
        return bits::loadBe32(digest.data());
    }
    // Pure-core fallback when no SHA-256 provider is registered in isolated unit tests.
    uint64_t h = 0xcbf29ce484222325ULL;
    const auto mix = [&](uint8_t b) noexcept { h = (h ^ b) * 0x100000001b3ULL; };
    for (const char c : first) mix(static_cast<uint8_t>(c));
    mix(0U);
    for (const char c : second) mix(static_cast<uint8_t>(c));
    return static_cast<uint32_t>((h >> 32U) ^ h);
}

} // namespace

uint32_t computeVirtualRefreshCeilingHz(HostPlatform platform, VirtualDisplayDriverId driverId,
                                        uint32_t height, uint32_t windowsBuild, uint32_t kwinMajor,
                                        uint32_t kwinMinor, uint32_t macMaxRefreshHz) noexcept {
    const uint32_t safeHeight = std::max(height, VDISPLAY_MIN_HEIGHT);
    switch (platform) {
    case HostPlatform::Windows:
        if (driverId == VirtualDisplayDriverId::Satellite) {
            if (windowsBuild >= WIN11_24H2_BUILD) return VDISPLAY_WIN24H2_MAX_HZ;
            const double raw =
                WIN_PRE24H2_MAX_HSCAN_HZ / (static_cast<double>(safeHeight) * BLANKING_OVERHEAD);
            const auto clamped = static_cast<uint32_t>(std::floor(raw));
            return std::clamp(clamped, VDISPLAY_FALLBACK_FPS, VDISPLAY_WIN22H2_MAX_HZ);
        }
        return THIRD_PARTY_VDD_MAX_HZ;

    case HostPlatform::Linux:
        switch (driverId) {
        case VirtualDisplayDriverId::KWin:
            if (kwinMajor > 6U || (kwinMajor == 6U && kwinMinor >= 6U)) {
                return VDISPLAY_LINUX_HIGH_HZ;
            }
            return VDISPLAY_LINUX_KWIN_LEGACY_HZ;
        case VirtualDisplayDriverId::Hyprland:
        case VirtualDisplayDriverId::Sway:
        case VirtualDisplayDriverId::Gamescope:
            return VDISPLAY_LINUX_HIGH_HZ;
        case VirtualDisplayDriverId::Mutter:
            return VDISPLAY_LINUX_MUTTER_HZ;
        default:
            return VDISPLAY_FALLBACK_FPS;
        }

    case HostPlatform::MacOS:
        return snapMacRefreshHz(
            macMaxRefreshHz > 0U ? macMaxRefreshHz : VDISPLAY_MAC_DEFAULT_MAX_HZ,
            macMaxRefreshHz > 0U ? macMaxRefreshHz : VDISPLAY_MAC_DEFAULT_MAX_HZ);
    }
    return VDISPLAY_FALLBACK_FPS;
}

uint32_t snapMacRefreshHz(uint32_t targetHz, uint32_t ceilingHz) noexcept {
    const uint32_t cap = std::max(ceilingHz, MAC_SUPPORTED_RATES.front());
    const uint32_t clamped = std::min(std::max(targetHz, MAC_SUPPORTED_RATES.front()), cap);
    uint32_t best = MAC_SUPPORTED_RATES.front();
    for (const uint32_t rate : MAC_SUPPORTED_RATES) {
        if (rate <= clamped) best = rate;
    }
    return best;
}

VirtualDisplayMode computeVirtualDisplayMode(const VirtualDisplayModeRequest& req) noexcept {
    VirtualDisplayMode out;
    const uint32_t maxW = positiveMin(req.viewerCodecMaxWidth, req.hostEncoderMaxWidth);
    const uint32_t maxH = positiveMin(req.viewerCodecMaxHeight, req.hostEncoderMaxHeight);

    uint32_t srcW = req.viewerDisplayWidth;
    uint32_t srcH = req.viewerDisplayHeight;
    if (srcW < VDISPLAY_MIN_WIDTH || srcH < VDISPLAY_MIN_HEIGHT) {
        out.usedFallbackMode = true;
        srcW = VDISPLAY_FALLBACK_WIDTH;
        srcH = VDISPLAY_FALLBACK_HEIGHT;
    }

    uint32_t targetW = srcW;
    uint32_t targetH = srcH;
    if (maxW >= VDISPLAY_MIN_WIDTH && maxH >= VDISPLAY_MIN_HEIGHT &&
        (targetW > maxW || targetH > maxH)) {
        // Aspect-preserving clamp inside the encoder/codec box.
        if (uint64_t{maxW} * srcH <= uint64_t{maxH} * srcW) {
            targetW = maxW;
            targetH = static_cast<uint32_t>((uint64_t{srcH} * maxW + srcW / 2U) / srcW);
        } else {
            targetH = maxH;
            targetW = static_cast<uint32_t>((uint64_t{srcW} * maxH + srcH / 2U) / srcH);
        }
    }

    targetW = floorEven(std::max(targetW, VDISPLAY_MIN_WIDTH));
    targetH = floorEven(std::max(targetH, VDISPLAY_MIN_HEIGHT));
    if (maxW >= VDISPLAY_MIN_WIDTH) targetW = std::min(targetW, floorEven(maxW));
    if (maxH >= VDISPLAY_MIN_HEIGHT) targetH = std::min(targetH, floorEven(maxH));

    out.width = targetW;
    out.height = targetH;

    uint32_t viewerFps = positiveMin(req.viewerDisplayRefreshHz, req.viewerCodecMaxFps);
    if (viewerFps == 0U) {
        viewerFps = VDISPLAY_FALLBACK_FPS;
        out.usedFallbackMode = true;
    }
    uint32_t streamFps = positiveMin(viewerFps, req.hostEncoderMaxFps);
    if (streamFps == 0U) {
        streamFps = VDISPLAY_FALLBACK_FPS;
        out.usedFallbackMode = true;
    }

    const uint32_t ceilingHz = computeVirtualRefreshCeilingHz(
        req.platform, req.driverId, out.height, req.windowsBuild, req.kwinVersionMajor,
        req.kwinVersionMinor, req.macMaxRefreshHz);
    out.ceilingHz = ceilingHz;
    out.streamFps = std::min(streamFps, ceilingHz);

    uint32_t desiredVirtualHz = out.streamFps;
    switch (req.refreshMultiplier) {
    case RefreshMultiplier::X1:
        desiredVirtualHz = out.streamFps;
        break;
    case RefreshMultiplier::X2:
        desiredVirtualHz = std::min(out.streamFps * 2U, ceilingHz);
        break;
    case RefreshMultiplier::X4:
        desiredVirtualHz = std::min(out.streamFps * 4U, ceilingHz);
        break;
    case RefreshMultiplier::Max:
        desiredVirtualHz = ceilingHz;
        break;
    }

    if (req.platform == HostPlatform::MacOS) {
        desiredVirtualHz = snapMacRefreshHz(desiredVirtualHz, ceilingHz);
    } else {
        desiredVirtualHz = std::clamp(desiredVirtualHz, out.streamFps, ceilingHz);
    }
    out.virtualRefreshHz = desiredVirtualHz;

    out.hdr10 = req.hdr10Requested && req.hdr10Supported;
    out.bitsPerComponent = out.hdr10 ? 10U : 8U;
    return out;
}

uint8_t deriveClientIdentitySlot(std::string_view machineId, std::string_view viewerDeviceId,
                                 Sha256ChunksFn sha256) noexcept {
    const uint32_t word0 = hashPairWord0(machineId, viewerDeviceId, sha256);
    return static_cast<uint8_t>((word0 % VDISPLAY_IDENTITY_SLOTS) + 1U);
}

uint32_t deriveClientDisplaySerial(std::string_view machineId, std::string_view viewerDeviceId,
                                   Sha256ChunksFn sha256) noexcept {
    const uint32_t serial = hashPairWord0(machineId, viewerDeviceId, sha256);
    return serial != 0U ? serial : 1U;
}

} // namespace satellite::screen
