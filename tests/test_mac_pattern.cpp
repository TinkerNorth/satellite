// SPDX-License-Identifier: LGPL-3.0-or-later
// NV12 BT.709 test pattern rendering and 32-bit barcode round-trips.
#include "adapters/screen/mac_pattern.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

using namespace satellite::screen;

namespace {

uint8_t clampByte(int value) noexcept {
    if (value < 0) return 0U;
    if (value > 255) return 255U;
    return static_cast<uint8_t>(value);
}

// BT.709 limited-range NV12 -> RGB24 for barcode decode cross-checking.
std::vector<uint8_t> nv12ToRgb24(const std::vector<uint8_t>& yPlane,
                                 const std::vector<uint8_t>& uvPlane, uint32_t width,
                                 uint32_t height) {
    std::vector<uint8_t> rgb(static_cast<size_t>(width) * height * 3U, 0U);
    for (uint32_t y = 0U; y < height; ++y) {
        for (uint32_t x = 0U; x < width; ++x) {
            const int luma = static_cast<int>(yPlane[static_cast<size_t>(y) * width + x]) - 16;
            const size_t uvOff = static_cast<size_t>(y / 2U) * width + (x & ~1U);
            const int cb = static_cast<int>(uvPlane[uvOff]) - 128;
            const int cr = static_cast<int>(uvPlane[uvOff + 1U]) - 128;
            const int r = (298 * luma + 459 * cr + 128) / 256;
            const int g = (298 * luma - 55 * cb - 136 * cr + 128) / 256;
            const int b = (298 * luma + 541 * cb + 128) / 256;
            const size_t off = (static_cast<size_t>(y) * width + x) * 3U;
            rgb[off + 0U] = clampByte(r);
            rgb[off + 1U] = clampByte(g);
            rgb[off + 2U] = clampByte(b);
        }
    }
    return rgb;
}

void testBarcodeRoundTrips() {
    TEST("barcode round-trips through NV12 Y plane and RGB conversion across frame numbers");
    constexpr std::array<uint32_t, 7> FRAMES = {0U,          1U,          2U,         42U,
                                                0x12345678U, 0xDEADBEEFU, 0xFFFFFFFFU};
    for (const uint32_t width : {64U, 1280U, 1920U}) {
        const uint32_t height = (width == 64U) ? 64U : (width == 1280U ? 720U : 1080U);
        const size_t yStride = static_cast<size_t>(width) + 32U;
        const size_t uvStride = static_cast<size_t>(width) + 32U;
        std::vector<uint8_t> yPlane(yStride * height, 0U);
        std::vector<uint8_t> uvPlane(uvStride * (height / 2U), 0U);
        const Nv12Surface surface{yPlane.data(), yStride, uvPlane.data(), uvStride};

        for (const uint32_t frameId : FRAMES) {
            const PatternRenderParams params{width, height, frameId, frameId * 16ULL, 60U};
            EXPECT(renderPatternNv12(params, surface));
            uint32_t decodedY = 0U;
            EXPECT(decodePatternBarcodeFromY(yPlane.data(), width, height, yStride, decodedY));
            EXPECT_EQ(decodedY, frameId);
        }
    }

    TEST("RGB barcode decoder matches NV12 rendering");
    constexpr uint32_t W = 320U;
    constexpr uint32_t H = 180U;
    std::vector<uint8_t> yPlane(static_cast<size_t>(W) * H, 0U);
    std::vector<uint8_t> uvPlane(static_cast<size_t>(W) * (H / 2U), 0U);
    const Nv12Surface surface{yPlane.data(), W, uvPlane.data(), W};
    EXPECT(renderPatternNv12({W, H, 0xA55A1234U, 12345ULL, 60U}, surface));
    const std::vector<uint8_t> rgb = nv12ToRgb24(yPlane, uvPlane, W, H);
    uint32_t decodedRgb = 0U;
    EXPECT(
        decodePatternBarcodeFromRgb(rgb.data(), W, H, static_cast<size_t>(W) * 3U, 3U, decodedRgb));
    EXPECT_EQ(decodedRgb, 0xA55A1234U);
}

void testLimitedRangeAndMotion() {
    TEST("NV12 samples stay inside BT.709 limited range and consecutive frames move");
    constexpr uint32_t W = 320U;
    constexpr uint32_t H = 180U;
    std::vector<uint8_t> y0(static_cast<size_t>(W) * H, 0U);
    std::vector<uint8_t> uv0(static_cast<size_t>(W) * (H / 2U), 0U);
    std::vector<uint8_t> y1(static_cast<size_t>(W) * H, 0U);
    std::vector<uint8_t> uv1(static_cast<size_t>(W) * (H / 2U), 0U);
    EXPECT(renderPatternNv12({W, H, 10U, 166ULL, 60U}, {y0.data(), W, uv0.data(), W}));
    EXPECT(renderPatternNv12({W, H, 11U, 183ULL, 60U}, {y1.data(), W, uv1.data(), W}));

    const auto [minY, maxY] = std::minmax_element(y0.begin(), y0.end());
    const auto [minUv, maxUv] = std::minmax_element(uv0.begin(), uv0.end());
    EXPECT(*minY >= 16U && *maxY <= 235U);
    EXPECT(*minUv >= 16U && *maxUv <= 240U);
    EXPECT(y0 != y1);
}

void testInvalidInputsRejected() {
    TEST("invalid dimensions, odd sizes, or short strides are rejected");
    std::vector<uint8_t> buf(size_t{64} * 64U, 0U);
    EXPECT(!renderPatternNv12({32U, 64U, 0U, 0U, 60U}, {buf.data(), 64U, buf.data(), 64U}));
    EXPECT(!renderPatternNv12({65U, 64U, 0U, 0U, 60U}, {buf.data(), 66U, buf.data(), 66U}));
    EXPECT(!renderPatternNv12({64U, 64U, 0U, 0U, 60U}, {nullptr, 64U, buf.data(), 64U}));
    EXPECT(!renderPatternNv12({64U, 64U, 0U, 0U, 60U}, {buf.data(), 32U, buf.data(), 64U}));
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_pattern", [] {
        testBarcodeRoundTrips();
        testLimitedRangeAndMotion();
        testInvalidInputsRejected();
    });
}
