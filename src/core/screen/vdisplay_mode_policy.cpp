// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_mode_policy.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <bit>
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

// Pure FIPS 180-4 SHA-256 over two pieces separated by a NUL byte, returning the
// first 32 bits big-endian so core stays zero-dependency on OpenSSL/libsodium.
std::array<uint32_t, 8> sha256Pair(std::string_view first, std::string_view second) noexcept {
    static constexpr std::array<uint32_t, 64> K = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
        0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
        0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
        0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
        0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
        0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
        0xc67178f2U,
    };

    std::array<uint32_t, 8> h = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
    };

    std::array<uint8_t, 64> block{};
    size_t blockLen = 0U;
    uint64_t totalBytes = 0U;

    const auto compress = [&]() noexcept {
        std::array<uint32_t, 64> w{};
        for (size_t i = 0U; i < 16U; ++i) { w[i] = bits::loadBe32(block.data() + i * 4U); }
        for (size_t i = 16U; i < 64U; ++i) {
            const uint32_t s0 =
                std::rotr(w[i - 15U], 7) ^ std::rotr(w[i - 15U], 18) ^ (w[i - 15U] >> 3U);
            const uint32_t s1 =
                std::rotr(w[i - 2U], 17) ^ std::rotr(w[i - 2U], 19) ^ (w[i - 2U] >> 10U);
            w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
        }
        uint32_t a = h[0];
        uint32_t b = h[1];
        uint32_t c = h[2];
        uint32_t d = h[3];
        uint32_t e = h[4];
        uint32_t f = h[5];
        uint32_t g = h[6];
        uint32_t hv = h[7];
        for (size_t i = 0U; i < 64U; ++i) {
            const uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hv + s1 + ch + K[i] + w[i];
            const uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;
            hv = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hv;
    };

    const auto feedByte = [&](uint8_t byte) noexcept {
        block[blockLen++] = byte;
        totalBytes++;
        if (blockLen == 64U) {
            compress();
            blockLen = 0U;
        }
    };

    for (const char ch : first) feedByte(static_cast<uint8_t>(ch));
    feedByte(0U);
    for (const char ch : second) feedByte(static_cast<uint8_t>(ch));

    const uint64_t totalBits = totalBytes * 8ULL;
    feedByte(0x80U);
    while (blockLen != 56U) feedByte(0U);
    std::array<uint8_t, 8> lenBytes{};
    bits::storeBe64(lenBytes.data(), totalBits);
    for (const uint8_t b : lenBytes) feedByte(b);
    return h;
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

uint8_t deriveClientIdentitySlot(std::string_view machineId,
                                 std::string_view viewerDeviceId) noexcept {
    const std::array<uint32_t, 8> digest = sha256Pair(machineId, viewerDeviceId);
    return static_cast<uint8_t>((digest[0] % VDISPLAY_IDENTITY_SLOTS) + 1U);
}

uint32_t deriveClientDisplaySerial(std::string_view machineId,
                                   std::string_view viewerDeviceId) noexcept {
    const std::array<uint32_t, 8> digest = sha256Pair(machineId, viewerDeviceId);
    const uint32_t serial = digest[0];
    return serial != 0U ? serial : 1U;
}

} // namespace satellite::screen
