// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_color_math.h"
#include "test_util.h"

#include <cmath>
#include <vector>

using namespace satellite::screen;

namespace {

bool nearInt(int a, int b, int tol = 1) { return std::abs(a - b) <= tol; }

void testBt709LimitedKnownColors() {
    TEST("BT.709 limited range maps canonical RGB primaries and greys to exact YCbCr");
    // ITU-R BT.709 limited: Black (16,128,128), White (235,128,128),
    // Red (63,102,240), Green (173,42,26), Blue (32,240,118).
    const Yuv8 black = rgbToBt709Limited({0.0f, 0.0f, 0.0f});
    EXPECT_EQ(black.y, uint8_t{16});
    EXPECT_EQ(black.u, uint8_t{128});
    EXPECT_EQ(black.v, uint8_t{128});

    const Yuv8 white = rgbToBt709Limited({1.0f, 1.0f, 1.0f});
    EXPECT_EQ(white.y, uint8_t{235});
    EXPECT_EQ(white.u, uint8_t{128});
    EXPECT_EQ(white.v, uint8_t{128});

    const Yuv8 red = rgbToBt709Limited({1.0f, 0.0f, 0.0f});
    EXPECT(nearInt(red.y, 63));
    EXPECT(nearInt(red.u, 102));
    EXPECT(nearInt(red.v, 240));

    const Yuv8 green = rgbToBt709Limited({0.0f, 1.0f, 0.0f});
    EXPECT(nearInt(green.y, 173));
    EXPECT(nearInt(green.u, 42));
    EXPECT(nearInt(green.v, 26));

    const Yuv8 blue = rgbToBt709Limited({0.0f, 0.0f, 1.0f});
    EXPECT(nearInt(blue.y, 32));
    EXPECT(nearInt(blue.u, 240));
    EXPECT(nearInt(blue.v, 118));
}

void testHdr10AndScRgbTonemap() {
    TEST("ST.2084 PQ EOTF maps 0 to 0 nits, ~0.5807 to ~203 nits, and 1.0 to 10000 nits");
    EXPECT(std::abs(pqToLinearNits(0.0f)) < 1e-4f);
    EXPECT(std::abs(pqToLinearNits(1.0f) - 10000.0f) < 1.0f);
    const float nits203 = pqToLinearNits(0.58068888f);
    EXPECT_TELLING(std::abs(nits203 - 203.0f) < 1.0f, "got " << nits203);

    TEST("BT.2020 to BT.709 matrix preserves neutral D65 white");
    const RgbFloat w = bt2020ToBt709Linear({1.0f, 1.0f, 1.0f});
    EXPECT(std::abs(w.r - 1.0f) < 1e-3f);
    EXPECT(std::abs(w.g - 1.0f) < 1e-3f);
    EXPECT(std::abs(w.b - 1.0f) < 1e-3f);

    TEST("HDR10 and scRGB tonemapping is monotonic, maps black to 0 and compresses peaks to <= 1");
    const RgbFloat hdrBlack = hdr10PqToSdr({0.0f, 0.0f, 0.0f}, 203.0f, 1000.0f);
    EXPECT(hdrBlack.r == 0.0f && hdrBlack.g == 0.0f && hdrBlack.b == 0.0f);
    const RgbFloat hdrMid = hdr10PqToSdr({0.58068888f, 0.58068888f, 0.58068888f}, 203.0f, 1000.0f);
    const RgbFloat hdrPeak = hdr10PqToSdr({0.751827f, 0.751827f, 0.751827f}, 203.0f, 1000.0f);
    EXPECT(hdrMid.r > 0.75f && hdrMid.r < 0.99f);
    EXPECT(hdrPeak.r > hdrMid.r && hdrPeak.r <= 1.0f);

    // scRGB 1.0 = 80 nits; 203 / 80 = 2.5375 matches HDR10 203 nits.
    const RgbFloat scMid =
        scRgbToSdr({203.0f / 80.0f, 203.0f / 80.0f, 203.0f / 80.0f}, 203.0f, 1000.0f);
    EXPECT(std::abs(scMid.r - hdrMid.r) < 0.01f);
}

void testRotationAndAspectFit() {
    TEST("computeFitRect letterboxes 16:9 inside 4:3 and pillarboxes portrait 90-degree rotated");
    const FitRect letter = computeFitRect(1920, 1080, DisplayRotation::Identity, 1280, 960);
    EXPECT_EQ(letter.x, 0U);
    EXPECT_EQ(letter.y, 120U);
    EXPECT_EQ(letter.width, 1280U);
    EXPECT_EQ(letter.height, 720U);

    // 1920x1080 rotated 90 degrees becomes 1080x1920 inside 1920x1080 -> height 1080, width 608
    // (even).
    const FitRect pillar = computeFitRect(1920, 1080, DisplayRotation::Rotate90, 1920, 1080);
    EXPECT_EQ(pillar.height, 1080U);
    EXPECT(pillar.width == 608U || pillar.width == 606U);
    EXPECT_EQ(pillar.x * 2U + pillar.width, 1920U);

    TEST("mapDesktopToSourceUv maps corners consistently for 0, 90, 180, 270 degrees");
    const UvCoord id = mapDesktopToSourceUv(0.25f, 0.75f, DisplayRotation::Identity);
    EXPECT(std::abs(id.u - 0.25f) < 1e-5f && std::abs(id.v - 0.75f) < 1e-5f);
    const UvCoord r180 = mapDesktopToSourceUv(0.25f, 0.75f, DisplayRotation::Rotate180);
    EXPECT(std::abs(r180.u - 0.75f) < 1e-5f && std::abs(r180.v - 0.25f) < 1e-5f);
    const UvCoord r90 = mapDesktopToSourceUv(0.0f, 0.0f, DisplayRotation::Rotate90);
    EXPECT(std::abs(r90.u - 0.0f) < 1e-5f && std::abs(r90.v - 1.0f) < 1e-5f);
    const UvCoord r270 = mapDesktopToSourceUv(0.0f, 0.0f, DisplayRotation::Rotate270);
    EXPECT(std::abs(r270.u - 1.0f) < 1e-5f && std::abs(r270.v - 0.0f) < 1e-5f);
}

void testCursorBlendingAllThreeShapes() {
    TEST("color cursor blends BGRA straight alpha over background RGB");
    // cursor BGRA = (B=0, G=0, R=200, A=128) over bg RGB (0, 200, 0)
    const auto blended =
        blendCursorPixel({0, 200, 0}, CursorShapeKind::Color, {0, 0, 200, 128}, 0, 0);
    EXPECT(nearInt(blended[0], 100));
    EXPECT(nearInt(blended[1], 100));
    EXPECT(nearInt(blended[2], 0));

    TEST("masked color cursor replaces on alpha 0x00 and XORs on alpha 0xFF");
    const auto replaced =
        blendCursorPixel({10, 20, 30}, CursorShapeKind::MaskedColor, {40, 50, 60, 0x00}, 0, 0);
    EXPECT_EQ(replaced[0], uint8_t{60});
    EXPECT_EQ(replaced[1], uint8_t{50});
    EXPECT_EQ(replaced[2], uint8_t{40});

    const auto xored = blendCursorPixel({0xAA, 0x55, 0x0F}, CursorShapeKind::MaskedColor,
                                        {0xF0, 0xFF, 0xFF, 0xFF}, 0, 0);
    EXPECT_EQ(xored[0], uint8_t{0x55});
    EXPECT_EQ(xored[1], uint8_t{0xAA});
    EXPECT_EQ(xored[2], uint8_t{0xFF});

    TEST("monochrome cursor applies (bg & AND) ^ XOR");
    const auto keep = blendCursorPixel({12, 34, 56}, CursorShapeKind::Monochrome, {}, 0xFF, 0x00);
    EXPECT_EQ(keep[0], uint8_t{12});
    EXPECT_EQ(keep[1], uint8_t{34});
    EXPECT_EQ(keep[2], uint8_t{56});

    const auto invert =
        blendCursorPixel({0x0F, 0xF0, 0xAA}, CursorShapeKind::Monochrome, {}, 0xFF, 0xFF);
    EXPECT_EQ(invert[0], uint8_t{0xF0});
    EXPECT_EQ(invert[1], uint8_t{0x0F});
    EXPECT_EQ(invert[2], uint8_t{0x55});

    const auto forceWhite =
        blendCursorPixel({10, 20, 30}, CursorShapeKind::Monochrome, {}, 0x00, 0xFF);
    EXPECT_EQ(forceWhite[0], uint8_t{255});
    EXPECT_EQ(forceWhite[1], uint8_t{255});
    EXPECT_EQ(forceWhite[2], uint8_t{255});
}

void testNv12ReferenceConversion() {
    TEST("reference NV12 conversion outputs exact Y and interleaved UV planes");
    constexpr uint32_t W = 4;
    constexpr uint32_t H = 4;
    constexpr size_t PIXELS = static_cast<size_t>(W) * H;
    std::vector<uint8_t> rgb(PIXELS * 3U, 0);
    for (size_t i = 0; i < PIXELS; i++) {
        rgb[i * 3U + 0U] = 255;
        rgb[i * 3U + 1U] = 0;
        rgb[i * 3U + 2U] = 0;
    }
    std::vector<uint8_t> yPlane;
    std::vector<uint8_t> uvPlane;
    convertRgb8ToNv12Reference(rgb, W, H, yPlane, uvPlane);
    EXPECT_EQ(yPlane.size(), PIXELS);
    EXPECT_EQ(uvPlane.size(), PIXELS / 2U);
    for (const uint8_t y : yPlane) EXPECT(nearInt(y, 63));
    for (size_t i = 0; i < uvPlane.size(); i += 2U) {
        EXPECT(nearInt(uvPlane[i], 102));
        EXPECT(nearInt(uvPlane[i + 1U], 240));
    }
}

void testBt2020PqAndP010Reference() {
    TEST("ST.2084 PQ OETF inverts EOTF and BT.709->BT.2020 preserves D65 white");
    EXPECT(std::abs(linearNitsToPq(0.0f)) < 1e-4f);
    EXPECT(std::abs(linearNitsToPq(10000.0f) - 1.0f) < 1e-4f);
    const float pq203 = linearNitsToPq(203.0f);
    EXPECT(std::abs(pq203 - 0.58068888f) < 1e-3f);
    EXPECT(std::abs(pqToLinearNits(pq203) - 203.0f) < 0.5f);

    const RgbFloat w2020 = bt709ToBt2020Linear({1.0f, 1.0f, 1.0f});
    EXPECT(std::abs(w2020.r - 1.0f) < 1e-3f);
    EXPECT(std::abs(w2020.g - 1.0f) < 1e-3f);
    EXPECT(std::abs(w2020.b - 1.0f) < 1e-3f);

    TEST("BT.2020 10-bit limited-range YCbCr maps black/white to 64/940 and P010 left-shifts by 6");
    const Yuv10 black = rgbToBt2020PqLimited10({0.0f, 0.0f, 0.0f});
    EXPECT_EQ(black.y, LIMITED_Y10_BLACK);
    EXPECT_EQ(black.u, LIMITED_UV10_NEUTRAL);
    EXPECT_EQ(black.v, LIMITED_UV10_NEUTRAL);
    EXPECT_EQ(black.p010Y(), static_cast<uint16_t>(64U << 6U));

    const Yuv10 white = rgbToBt2020PqLimited10({1.0f, 1.0f, 1.0f});
    EXPECT_EQ(white.y, LIMITED_Y10_WHITE);
    EXPECT_EQ(white.u, LIMITED_UV10_NEUTRAL);
    EXPECT_EQ(white.v, LIMITED_UV10_NEUTRAL);

    // scRGB 125.0 = 10000 nits peak white -> PQ 1.0 -> Y10 = 940
    const Yuv10 scPeak = scRgbToBt2020PqLimited10({125.0f, 125.0f, 125.0f});
    EXPECT_EQ(scPeak.y, LIMITED_Y10_WHITE);
    EXPECT(nearInt(scPeak.u, LIMITED_UV10_NEUTRAL, 1));
    EXPECT(nearInt(scPeak.v, LIMITED_UV10_NEUTRAL, 1));

    std::vector<RgbFloat> frame(16, {1.0f, 1.0f, 1.0f});
    std::vector<uint16_t> yPlane;
    std::vector<uint16_t> uvPlane;
    convertPqRgbFloatToP010Reference(frame, 4, 4, yPlane, uvPlane);
    EXPECT_EQ(yPlane.size(), size_t{16});
    EXPECT_EQ(uvPlane.size(), size_t{8});
    for (const uint16_t y : yPlane) EXPECT_EQ(y, static_cast<uint16_t>(LIMITED_Y10_WHITE << 6U));
    for (const uint16_t uv : uvPlane) {
        EXPECT_EQ(uv, static_cast<uint16_t>(LIMITED_UV10_NEUTRAL << 6U));
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_color_math", [] {
        testBt709LimitedKnownColors();
        testHdr10AndScRgbTonemap();
        testRotationAndAspectFit();
        testCursorBlendingAllThreeShapes();
        testNv12ReferenceConversion();
        testBt2020PqAndP010Reference();
    });
}
