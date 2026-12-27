// SPDX-License-Identifier: LGPL-3.0-or-later

// Tests for BT.709 limited-range pixel conversion and scaling to NV12 and I420.
#include "platform/linux/screen/linux_pixel_convert.h"
#include "test_util.h"

#include <cmath>
#include <cstdint>
#include <vector>

using namespace satellite::screen::linuxos;

namespace {

bool near(uint8_t got, int expected, int tol = 2) {
    return std::abs(static_cast<int>(got) - expected) <= tol;
}

void testXrgbToNv12Colors() {
    TEST("XRGB8888 (BGRx memory) black and white map to BT.709 limited-range Y=16/235, UV=128");
    const uint32_t w = 4;
    const uint32_t h = 4;
    const size_t pixels = size_t{w} * h;
    std::vector<uint8_t> src(pixels * 4U, 0);
    // Left half black (0,0,0), right half white (255,255,255).
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 2; x < w; x++) {
            const size_t off = (size_t{y} * w + x) * 4U;
            src[off + 0] = 255;
            src[off + 1] = 255;
            src[off + 2] = 255;
            src[off + 3] = 255;
        }
    }
    std::vector<uint8_t> yPlane(pixels, 0);
    std::vector<uint8_t> uvPlane(size_t{w} * (h / 2U), 0);
    const PixelSource ps{src.data(), src.size(), w, h, w * 4U, FOURCC_XRGB8888};
    const Nv12Dest dst{yPlane.data(), w, uvPlane.data(), w, w, h};
    EXPECT(convertToNv12Bt709(ps, dst));

    EXPECT(near(yPlane[0], 16));
    EXPECT(near(yPlane[2], 235));
    EXPECT(near(uvPlane[0], 128));
    EXPECT(near(uvPlane[1], 128));
    EXPECT(near(uvPlane[2], 128));
    EXPECT(near(uvPlane[3], 128));

    TEST("XRGB8888 pure red maps to BT.709 limited-range Y~63, U~102, V~240");
    std::vector<uint8_t> red(pixels * 4U, 0);
    for (size_t i = 0; i < pixels; i++) red[i * 4U + 2U] = 255; // R in BGRx
    const PixelSource psRed{red.data(), red.size(), w, h, w * 4U, FOURCC_XRGB8888};
    EXPECT(convertToNv12Bt709(psRed, dst));
    EXPECT_EQ(yPlane[0], uint8_t{63});
    // Exact floor division check for negative chroma numerator:
    // (-26*255 + 128) = -6502 -> floor(-6502 / 256) = -26 -> 128 - 26 = 102
    // (truncating division would have yielded -25 -> 103).
    EXPECT_EQ(uvPlane[0], uint8_t{102});
    EXPECT_EQ(uvPlane[1], uint8_t{240});
}

void testXrgb2101010AndI420Downscale() {
    TEST("XRGB2101010 white scales down 8x8 -> 4x4 into BT.709 I420 cleanly");
    const uint32_t sw = 8;
    const uint32_t sh = 8;
    const size_t srcPixels = size_t{sw} * sh;
    std::vector<uint8_t> src(srcPixels * 4U, 0);
    const uint32_t white10 = (0x3FFU << 20U) | (0x3FFU << 10U) | 0x3FFU;
    for (size_t i = 0; i < srcPixels; i++) {
        src[i * 4U + 0U] = static_cast<uint8_t>(white10 & 0xFFU);
        src[i * 4U + 1U] = static_cast<uint8_t>((white10 >> 8U) & 0xFFU);
        src[i * 4U + 2U] = static_cast<uint8_t>((white10 >> 16U) & 0xFFU);
        src[i * 4U + 3U] = static_cast<uint8_t>((white10 >> 24U) & 0xFFU);
    }
    const uint32_t dw = 4;
    const uint32_t dh = 4;
    const size_t dstChroma = size_t{dw / 2U} * (dh / 2U);
    std::vector<uint8_t> yPlane(size_t{dw} * dh, 0);
    std::vector<uint8_t> uPlane(dstChroma, 0);
    std::vector<uint8_t> vPlane(dstChroma, 0);
    const PixelSource ps{src.data(), src.size(), sw, sh, sw * 4U, FOURCC_XRGB2101010};
    const I420Dest dst{yPlane.data(), dw, uPlane.data(), dw / 2U, vPlane.data(), dw / 2U, dw, dh};
    EXPECT(convertToI420Bt709(ps, dst));
    EXPECT(near(yPlane[0], 235));
    EXPECT(near(uPlane[0], 128));
    EXPECT(near(vPlane[0], 128));
}

void testNv12ToI420() {
    TEST("NV12 source de-interleaves UV cleanly into I420");
    const uint32_t w = 4;
    const uint32_t h = 4;
    const size_t yBytes = size_t{w} * h;
    const size_t uvBytes = size_t{w} * (h / 2U);
    const size_t cBytes = size_t{w / 2U} * (h / 2U);
    std::vector<uint8_t> nv12(yBytes + uvBytes, 0);
    for (size_t i = 0; i < yBytes; i++) nv12[i] = 100;
    for (size_t i = 0; i < uvBytes; i += 2) {
        nv12[yBytes + i] = 90;      // U
        nv12[yBytes + i + 1] = 200; // V
    }
    std::vector<uint8_t> yPlane(yBytes, 0);
    std::vector<uint8_t> uPlane(cBytes, 0);
    std::vector<uint8_t> vPlane(cBytes, 0);
    const PixelSource ps{nv12.data(), nv12.size(), w, h, w, FOURCC_NV12, nv12.data() + yBytes, w};
    const I420Dest dst{yPlane.data(), w, uPlane.data(), w / 2U, vPlane.data(), w / 2U, w, h};
    EXPECT(convertToI420Bt709(ps, dst));
    EXPECT_EQ(yPlane[0], uint8_t{100});
    EXPECT_EQ(uPlane[0], uint8_t{90});
    EXPECT_EQ(vPlane[0], uint8_t{200});
}

void testRgb2101010ToP010Bt2020Pq() {
    TEST("XRGB2101010 converts to BT.2020 PQ limited-range P010 (Y=64..940 << 6, UV=512 << 6)");
    const uint32_t w = 4U;
    const uint32_t h = 4U;
    const size_t pixels = size_t{w} * h;
    std::vector<uint8_t> src(pixels * 4U, 0U);
    const uint32_t white10 = (0x3FFU << 20U) | (0x3FFU << 10U) | 0x3FFU;
    for (uint32_t y = 0U; y < h; ++y) {
        for (uint32_t x = 2U; x < w; ++x) {
            const size_t off = (size_t{y} * w + x) * 4U;
            src[off + 0U] = static_cast<uint8_t>(white10 & 0xFFU);
            src[off + 1U] = static_cast<uint8_t>((white10 >> 8U) & 0xFFU);
            src[off + 2U] = static_cast<uint8_t>((white10 >> 16U) & 0xFFU);
            src[off + 3U] = static_cast<uint8_t>((white10 >> 24U) & 0xFFU);
        }
    }

    std::vector<uint16_t> yPlane(pixels, 0U);
    std::vector<uint16_t> uvPlane(size_t{w} * (h / 2U), 0U);
    const PixelSource ps{src.data(), src.size(), w, h, w * 4U, FOURCC_XRGB2101010};
    const P010Dest dst{yPlane.data(), w * 2U, uvPlane.data(), w * 2U, w, h};
    EXPECT(convertToP010Bt2020Pq(ps, dst));

    EXPECT_EQ(static_cast<uint16_t>(yPlane[0] >> 6U), uint16_t{64});
    EXPECT_EQ(static_cast<uint16_t>(yPlane[2] >> 6U), uint16_t{940});
    EXPECT_EQ(static_cast<uint16_t>(uvPlane[0] >> 6U), uint16_t{512});
    EXPECT_EQ(static_cast<uint16_t>(uvPlane[1] >> 6U), uint16_t{512});
    EXPECT_EQ(static_cast<uint16_t>(uvPlane[2] >> 6U), uint16_t{512});
    EXPECT_EQ(static_cast<uint16_t>(uvPlane[3] >> 6U), uint16_t{512});
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_pixel_convert", [] {
        testXrgbToNv12Colors();
        testXrgb2101010AndI420Downscale();
        testNv12ToI420();
        testRgb2101010ToP010Bt2020Pq();
    });
}
