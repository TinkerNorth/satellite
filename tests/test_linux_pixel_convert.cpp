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
    std::vector<uint8_t> src(w * h * 4, 0);
    // Left half black (0,0,0), right half white (255,255,255).
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 2; x < w; x++) {
            const size_t off = (y * w + x) * 4;
            src[off + 0] = 255;
            src[off + 1] = 255;
            src[off + 2] = 255;
            src[off + 3] = 255;
        }
    }
    std::vector<uint8_t> yPlane(w * h, 0);
    std::vector<uint8_t> uvPlane(w * (h / 2), 0);
    const PixelSource ps{src.data(), src.size(), w, h, w * 4, FOURCC_XRGB8888};
    const Nv12Dest dst{yPlane.data(), w, uvPlane.data(), w, w, h};
    EXPECT(convertToNv12Bt709(ps, dst));

    EXPECT(near(yPlane[0], 16));
    EXPECT(near(yPlane[2], 235));
    EXPECT(near(uvPlane[0], 128));
    EXPECT(near(uvPlane[1], 128));
    EXPECT(near(uvPlane[2], 128));
    EXPECT(near(uvPlane[3], 128));

    TEST("XRGB8888 pure red maps to BT.709 limited-range Y~63, U~102, V~240");
    std::vector<uint8_t> red(w * h * 4, 0);
    for (size_t i = 0; i < w * h; i++) red[i * 4 + 2] = 255; // R in BGRx
    const PixelSource psRed{red.data(), red.size(), w, h, w * 4, FOURCC_XRGB8888};
    EXPECT(convertToNv12Bt709(psRed, dst));
    EXPECT(near(yPlane[0], 63));
    EXPECT(near(uvPlane[0], 102));
    EXPECT(near(uvPlane[1], 240));
}

void testXrgb2101010AndI420Downscale() {
    TEST("XRGB2101010 white scales down 8x8 -> 4x4 into BT.709 I420 cleanly");
    const uint32_t sw = 8;
    const uint32_t sh = 8;
    std::vector<uint8_t> src(sw * sh * 4, 0);
    const uint32_t white10 = (0x3FFU << 20U) | (0x3FFU << 10U) | 0x3FFU;
    for (size_t i = 0; i < sw * sh; i++) {
        src[i * 4 + 0] = static_cast<uint8_t>(white10 & 0xFFU);
        src[i * 4 + 1] = static_cast<uint8_t>((white10 >> 8U) & 0xFFU);
        src[i * 4 + 2] = static_cast<uint8_t>((white10 >> 16U) & 0xFFU);
        src[i * 4 + 3] = static_cast<uint8_t>((white10 >> 24U) & 0xFFU);
    }
    const uint32_t dw = 4;
    const uint32_t dh = 4;
    std::vector<uint8_t> yPlane(dw * dh, 0);
    std::vector<uint8_t> uPlane((dw / 2) * (dh / 2), 0);
    std::vector<uint8_t> vPlane((dw / 2) * (dh / 2), 0);
    const PixelSource ps{src.data(), src.size(), sw, sh, sw * 4, FOURCC_XRGB2101010};
    const I420Dest dst{yPlane.data(), dw, uPlane.data(), dw / 2, vPlane.data(), dw / 2, dw, dh};
    EXPECT(convertToI420Bt709(ps, dst));
    EXPECT(near(yPlane[0], 235));
    EXPECT(near(uPlane[0], 128));
    EXPECT(near(vPlane[0], 128));
}

void testNv12ToI420() {
    TEST("NV12 source de-interleaves UV cleanly into I420");
    const uint32_t w = 4;
    const uint32_t h = 4;
    std::vector<uint8_t> nv12(w * h + w * (h / 2), 0);
    for (size_t i = 0; i < w * h; i++) nv12[i] = 100;
    for (size_t i = 0; i < w * (h / 2); i += 2) {
        nv12[w * h + i] = 90;      // U
        nv12[w * h + i + 1] = 200; // V
    }
    std::vector<uint8_t> yPlane(w * h, 0);
    std::vector<uint8_t> uPlane((w / 2) * (h / 2), 0);
    std::vector<uint8_t> vPlane((w / 2) * (h / 2), 0);
    const PixelSource ps{nv12.data(), nv12.size(), w, h, w, FOURCC_NV12, nv12.data() + w * h, w};
    const I420Dest dst{yPlane.data(), w, uPlane.data(), w / 2, vPlane.data(), w / 2, w, h};
    EXPECT(convertToI420Bt709(ps, dst));
    EXPECT_EQ(yPlane[0], uint8_t{100});
    EXPECT_EQ(uPlane[0], uint8_t{90});
    EXPECT_EQ(vPlane[0], uint8_t{200});
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_pixel_convert", [] {
        testXrgbToNv12Colors();
        testXrgb2101010AndI420Downscale();
        testNv12ToI420();
    });
}
