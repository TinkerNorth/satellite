// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_mode_policy.h"
#include "net/sha256_util.h"
#include "test_util.h"

#include <set>

using namespace satellite::screen;

namespace {

void testRefreshCeilings() {
    TEST("refresh ceilings honor Win11 24H2 1000 Hz, pre-24H2 H-scan clamp, Linux compositors, "
         "and macOS snapping");
    EXPECT_EQ(computeVirtualRefreshCeilingHz(
                  HostPlatform::Windows, VirtualDisplayDriverId::Satellite, 2160, WIN11_24H2_BUILD),
              1000U);
    // Pre-24H2 4K: floor(1,050,000 / (2160 * 1.05)) = 462 Hz
    const uint32_t pre24h2_4k = computeVirtualRefreshCeilingHz(
        HostPlatform::Windows, VirtualDisplayDriverId::Satellite, 2160, WIN11_22H2_BUILD);
    EXPECT(pre24h2_4k >= 450U && pre24h2_4k <= 470U);
    // Pre-24H2 1080p clamped at VDISPLAY_WIN22H2_MAX_HZ (900 Hz)
    EXPECT_EQ(computeVirtualRefreshCeilingHz(
                  HostPlatform::Windows, VirtualDisplayDriverId::Satellite, 1080, WIN11_22H2_BUILD),
              900U);
    EXPECT_EQ(computeVirtualRefreshCeilingHz(HostPlatform::Windows, VirtualDisplayDriverId::SudoVda,
                                             1080, WIN11_24H2_BUILD),
              240U);

    EXPECT_EQ(computeVirtualRefreshCeilingHz(HostPlatform::Linux, VirtualDisplayDriverId::KWin,
                                             1080, 0, 6, 5),
              60U);
    EXPECT_EQ(computeVirtualRefreshCeilingHz(HostPlatform::Linux, VirtualDisplayDriverId::KWin,
                                             1080, 0, 6, 6),
              500U);
    EXPECT_EQ(
        computeVirtualRefreshCeilingHz(HostPlatform::Linux, VirtualDisplayDriverId::Mutter, 1080),
        240U);
    EXPECT_EQ(
        computeVirtualRefreshCeilingHz(HostPlatform::Linux, VirtualDisplayDriverId::Hyprland, 1080),
        500U);

    EXPECT_EQ(snapMacRefreshHz(90, 120), 60U);
    EXPECT_EQ(snapMacRefreshHz(120, 120), 120U);
    EXPECT_EQ(snapMacRefreshHz(180, 240), 144U);
    EXPECT_EQ(snapMacRefreshHz(240, 240), 240U);
    EXPECT_EQ(snapMacRefreshHz(240, 120), 120U);
}

void testModeNegotiationAndClamping() {
    TEST("computeVirtualDisplayMode applies aspect-preserving clamp, even dimensions, multipliers, "
         "and HDR10");
    VirtualDisplayModeRequest req;
    req.platform = HostPlatform::Windows;
    req.driverId = VirtualDisplayDriverId::Satellite;
    req.windowsBuild = WIN11_24H2_BUILD;
    req.viewerDisplayWidth = 2560;
    req.viewerDisplayHeight = 1440;
    req.viewerDisplayRefreshHz = 120;
    req.viewerCodecMaxWidth = 3840;
    req.viewerCodecMaxHeight = 2160;
    req.viewerCodecMaxFps = 120;
    req.hostEncoderMaxWidth = 3840;
    req.hostEncoderMaxHeight = 2160;
    req.hostEncoderMaxFps = 240;
    req.refreshMultiplier = RefreshMultiplier::X2;
    req.hdr10Requested = true;
    req.hdr10Supported = true;

    const auto m2x = computeVirtualDisplayMode(req);
    EXPECT(!m2x.usedFallbackMode);
    EXPECT_EQ(m2x.width, 2560U);
    EXPECT_EQ(m2x.height, 1440U);
    EXPECT_EQ(m2x.streamFps, 120U);
    EXPECT_EQ(m2x.virtualRefreshHz, 240U);
    EXPECT(m2x.hdr10);
    EXPECT_EQ(m2x.bitsPerComponent, uint8_t{10});

    req.refreshMultiplier = RefreshMultiplier::X4;
    EXPECT_EQ(computeVirtualDisplayMode(req).virtualRefreshHz, 480U);

    req.refreshMultiplier = RefreshMultiplier::Max;
    EXPECT_EQ(computeVirtualDisplayMode(req).virtualRefreshHz, 1000U);

    // Aspect-preserving clamp inside 1920x1080 box for 2560x1600 (16:10 -> 1728x1080)
    req.viewerDisplayWidth = 2560;
    req.viewerDisplayHeight = 1600;
    req.hostEncoderMaxWidth = 1920;
    req.hostEncoderMaxHeight = 1080;
    req.refreshMultiplier = RefreshMultiplier::X1;
    req.hdr10Supported = false;
    const auto clamped = computeVirtualDisplayMode(req);
    EXPECT_EQ(clamped.width, 1728U);
    EXPECT_EQ(clamped.height, 1080U);
    EXPECT((clamped.width & 1U) == 0U && (clamped.height & 1U) == 0U);
    EXPECT(!clamped.hdr10);
    EXPECT_EQ(clamped.bitsPerComponent, uint8_t{8});

    // Safe fallback when client sends zero dimensions/refresh
    VirtualDisplayModeRequest empty;
    const auto fallback = computeVirtualDisplayMode(empty);
    EXPECT(fallback.usedFallbackMode);
    EXPECT_EQ(fallback.width, VDISPLAY_FALLBACK_WIDTH);
    EXPECT_EQ(fallback.height, VDISPLAY_FALLBACK_HEIGHT);
    EXPECT_EQ(fallback.streamFps, VDISPLAY_FALLBACK_FPS);
}

void testDeterministicClientIdentity() {
    TEST("per-client identity slot and serial are deterministic, non-zero, and bounded");
    satellite::setSha256Provider(&satellite::net::sha256Chunks);
    const uint8_t slotA = deriveClientIdentitySlot("machine-alpha", "dish-phone-1");
    const uint8_t slotA2 = deriveClientIdentitySlot("machine-alpha", "dish-phone-1");
    EXPECT_EQ(slotA, slotA2);
    EXPECT(slotA >= 1U && slotA <= VDISPLAY_IDENTITY_SLOTS);

    const uint32_t serialA = deriveClientDisplaySerial("machine-alpha", "dish-phone-1");
    const uint32_t serialB = deriveClientDisplaySerial("machine-alpha", "dish-tv-2");
    EXPECT(serialA != 0U && serialB != 0U);
    EXPECT(serialA != serialB);
    // Exact SHA-256("machine-alpha\0dish-phone-1")[0..3] stability pin.
    const auto exact = satellite::net::sha256Chunks(
        {{"machine-alpha", std::string_view("\0", 1), "dish-phone-1"}});
    const uint32_t expectedWord = (uint32_t{exact[0]} << 24U) | (uint32_t{exact[1]} << 16U) |
                                  (uint32_t{exact[2]} << 8U) | uint32_t{exact[3]};
    EXPECT_EQ(serialA, expectedWord != 0U ? expectedWord : 1U);

    EXPECT_EQ(vdisplayEdidSerial(slotA), 0x53415400U | slotA);
    EXPECT_EQ(vdisplayEdidProductId(slotA), static_cast<uint16_t>(0x5600U | slotA));

    std::set<uint8_t> seenSlots;
    for (int i = 0; i < 64; ++i) {
        const uint8_t s = deriveClientIdentitySlot("host-1", "client-" + std::to_string(i));
        EXPECT(s >= 1U && s <= VDISPLAY_IDENTITY_SLOTS);
        seenSlots.insert(s);
    }
    EXPECT(seenSlots.size() > 8U);
}

} // namespace

int main() {
    return satellite::test::runMain("test_vdisplay_mode_policy", [] {
        testRefreshCeilings();
        testModeNegotiationAndClamping();
        testDeterministicClientIdentity();
    });
}
