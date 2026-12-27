// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_pixel_convert.h"

#include "core/bits.h"
#include "core/byte_order.h"
#include "core/screen/win_color_math.h"

#include <algorithm>
#include <cstring>

namespace satellite::screen::linuxos {

namespace {

struct Rgb8 {
    int32_t r = 0;
    int32_t g = 0;
    int32_t b = 0;
};

// ITU-R BT.709 limited-range (Y: 16..235, Cb/Cr: 16..240) fixed-point * 256:
//   Y  =  16 + ( 47*R + 157*G +  16*B + 128) >> 8
//   Cb = 128 + (-26*R -  87*G + 112*B + 128) >> 8
//   Cr = 128 + (112*R - 102*G -  10*B + 128) >> 8
uint8_t clampByte(int32_t v) noexcept {
    return static_cast<uint8_t>(std::clamp(v, int32_t{0}, int32_t{255}));
}

int32_t floorDiv256(int32_t x) noexcept { return x >= 0 ? (x / 256) : -((-x + 255) / 256); }

uint8_t bt709Y(Rgb8 c) noexcept {
    return clampByte(16 + floorDiv256(47 * c.r + 157 * c.g + 16 * c.b + 128));
}

uint8_t bt709U(Rgb8 c) noexcept {
    return clampByte(128 + floorDiv256(-26 * c.r - 87 * c.g + 112 * c.b + 128));
}

uint8_t bt709V(Rgb8 c) noexcept {
    return clampByte(128 + floorDiv256(112 * c.r - 102 * c.g - 10 * c.b + 128));
}

Rgb8 readRgbPixel(const uint8_t* p, uint32_t drmFormat) noexcept {
    switch (drmFormat) {
    case FOURCC_XRGB8888:
    case FOURCC_ARGB8888:
        return {p[2], p[1], p[0]};
    case FOURCC_XBGR8888:
    case FOURCC_ABGR8888:
        return {p[0], p[1], p[2]};
    case FOURCC_BGRX8888:
    case FOURCC_BGRA8888:
        return {p[1], p[2], p[3]};
    case FOURCC_RGBX8888:
    case FOURCC_RGBA8888:
        return {p[3], p[2], p[1]};
    case FOURCC_XRGB2101010:
    case FOURCC_ARGB2101010: {
        const uint32_t word = satellite::readLE32(p);
        return {static_cast<int32_t>((word >> 22U) & 0xFFU),
                static_cast<int32_t>((word >> 12U) & 0xFFU),
                static_cast<int32_t>((word >> 2U) & 0xFFU)};
    }
    case FOURCC_XBGR2101010:
    case FOURCC_ABGR2101010: {
        const uint32_t word = satellite::readLE32(p);
        return {static_cast<int32_t>((word >> 2U) & 0xFFU),
                static_cast<int32_t>((word >> 12U) & 0xFFU),
                static_cast<int32_t>((word >> 22U) & 0xFFU)};
    }
    default:
        return {};
    }
}

bool isSupportedRgbFormat(uint32_t drmFormat) noexcept {
    switch (drmFormat) {
    case FOURCC_XRGB8888:
    case FOURCC_ARGB8888:
    case FOURCC_XBGR8888:
    case FOURCC_ABGR8888:
    case FOURCC_BGRX8888:
    case FOURCC_BGRA8888:
    case FOURCC_RGBX8888:
    case FOURCC_RGBA8888:
    case FOURCC_XRGB2101010:
    case FOURCC_ARGB2101010:
    case FOURCC_XBGR2101010:
    case FOURCC_ABGR2101010:
        return true;
    default:
        return false;
    }
}

bool validRgbSource(const PixelSource& src) noexcept {
    if (src.data == nullptr || src.width == 0 || src.height == 0) return false;
    if (src.stride < src.width * 4U) return false;
    const size_t minBytes =
        static_cast<size_t>(src.height - 1U) * src.stride + size_t{src.width} * 4U;
    return src.dataSize >= minBytes;
}

bool validNv12Source(const PixelSource& src) noexcept {
    if (src.data == nullptr || src.width == 0 || src.height == 0) return false;
    if ((src.width % 2U) != 0 || (src.height % 2U) != 0) return false;
    if (src.stride < src.width) return false;
    const uint8_t* const uv =
        src.uvData != nullptr ? src.uvData : src.data + size_t{src.stride} * src.height;
    const uint32_t uvStride = src.uvStride > 0 ? src.uvStride : src.stride;
    if (uvStride < src.width) return false;
    if (src.uvData == nullptr) {
        const size_t need = size_t{src.stride} * src.height + size_t{uvStride} * (src.height / 2U);
        return src.dataSize >= need;
    }
    return uv != nullptr;
}

bool scaleNv12ToNv12(const PixelSource& src, const Nv12Dest& dst) noexcept {
    const uint8_t* const srcUv =
        src.uvData != nullptr ? src.uvData : src.data + size_t{src.stride} * src.height;
    const uint32_t srcUvStride = src.uvStride > 0 ? src.uvStride : src.stride;
    if (src.width == dst.width && src.height == dst.height) {
        for (uint32_t y = 0; y < dst.height; y++) {
            std::memcpy(dst.yPlane + size_t{y} * dst.yStride, src.data + size_t{y} * src.stride,
                        dst.width);
        }
        for (uint32_t y = 0; y < dst.height / 2U; y++) {
            std::memcpy(dst.uvPlane + size_t{y} * dst.uvStride, srcUv + size_t{y} * srcUvStride,
                        dst.width);
        }
        return true;
    }
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const uint8_t* const sRow = src.data + size_t{sy} * src.stride;
        uint8_t* const dRow = dst.yPlane + size_t{dy} * dst.yStride;
        for (uint32_t dx = 0; dx < dst.width; dx++) {
            const auto sx = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
            dRow[dx] = sRow[sx];
        }
    }
    const uint32_t cH = dst.height / 2U;
    const uint32_t cW = dst.width / 2U;
    for (uint32_t cy = 0; cy < cH; cy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{cy} * (src.height / 2U)) / cH);
        const uint8_t* const sRow = srcUv + size_t{sy} * srcUvStride;
        uint8_t* const dRow = dst.uvPlane + size_t{cy} * dst.uvStride;
        for (uint32_t cx = 0; cx < cW; cx++) {
            const auto sx = static_cast<uint32_t>((uint64_t{cx} * (src.width / 2U)) / cW);
            dRow[size_t{cx} * 2U] = sRow[size_t{sx} * 2U];
            dRow[size_t{cx} * 2U + 1U] = sRow[size_t{sx} * 2U + 1U];
        }
    }
    return true;
}

bool scaleNv12ToI420(const PixelSource& src, const I420Dest& dst) noexcept {
    const uint8_t* const srcUv =
        src.uvData != nullptr ? src.uvData : src.data + size_t{src.stride} * src.height;
    const uint32_t srcUvStride = src.uvStride > 0 ? src.uvStride : src.stride;
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const uint8_t* const sRow = src.data + size_t{sy} * src.stride;
        uint8_t* const dRow = dst.yPlane + size_t{dy} * dst.yStride;
        if (src.width == dst.width) {
            std::memcpy(dRow, sRow, dst.width);
        } else {
            for (uint32_t dx = 0; dx < dst.width; dx++) {
                const auto sx = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
                dRow[dx] = sRow[sx];
            }
        }
    }
    const uint32_t cH = dst.height / 2U;
    const uint32_t cW = dst.width / 2U;
    for (uint32_t cy = 0; cy < cH; cy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{cy} * (src.height / 2U)) / cH);
        const uint8_t* const sRow = srcUv + size_t{sy} * srcUvStride;
        uint8_t* const dU = dst.uPlane + size_t{cy} * dst.uStride;
        uint8_t* const dV = dst.vPlane + size_t{cy} * dst.vStride;
        for (uint32_t cx = 0; cx < cW; cx++) {
            const auto sx = static_cast<uint32_t>((uint64_t{cx} * (src.width / 2U)) / cW);
            dU[cx] = sRow[size_t{sx} * 2U];
            dV[cx] = sRow[size_t{sx} * 2U + 1U];
        }
    }
    return true;
}

RgbFloat readRgbFloatPixel(const uint8_t* p, uint32_t drmFormat) noexcept {
    constexpr float INV_255 = 1.0F / 255.0F;
    constexpr float INV_1023 = 1.0F / 1023.0F;
    switch (drmFormat) {
    case FOURCC_XRGB2101010:
    case FOURCC_ARGB2101010: {
        const uint32_t word = satellite::readLE32(p);
        return {static_cast<float>((word >> 20U) & 0x3FFU) * INV_1023,
                static_cast<float>((word >> 10U) & 0x3FFU) * INV_1023,
                static_cast<float>(word & 0x3FFU) * INV_1023};
    }
    case FOURCC_XBGR2101010:
    case FOURCC_ABGR2101010: {
        const uint32_t word = satellite::readLE32(p);
        return {static_cast<float>(word & 0x3FFU) * INV_1023,
                static_cast<float>((word >> 10U) & 0x3FFU) * INV_1023,
                static_cast<float>((word >> 20U) & 0x3FFU) * INV_1023};
    }
    default: {
        const Rgb8 c = readRgbPixel(p, drmFormat);
        return {static_cast<float>(c.r) * INV_255, static_cast<float>(c.g) * INV_255,
                static_cast<float>(c.b) * INV_255};
    }
    }
}

bool validP010Source(const PixelSource& src) noexcept {
    if (src.data == nullptr || src.width == 0 || src.height == 0) return false;
    if ((src.width % 2U) != 0 || (src.height % 2U) != 0) return false;
    if (src.stride < src.width * 2U) return false;
    const uint32_t uvStride = src.uvStride > 0 ? src.uvStride : src.stride;
    if (uvStride < src.width * 2U) return false;
    if (src.uvData == nullptr) {
        const size_t need = size_t{src.stride} * src.height + size_t{uvStride} * (src.height / 2U);
        return src.dataSize >= need;
    }
    return true;
}

bool scaleP010ToP010(const PixelSource& src, const P010Dest& dst) noexcept {
    const uint8_t* const srcUv =
        src.uvData != nullptr ? src.uvData : src.data + size_t{src.stride} * src.height;
    const uint32_t srcUvStride = src.uvStride > 0 ? src.uvStride : src.stride;
    auto* const dstYBytes = reinterpret_cast<uint8_t*>(dst.yPlane);
    auto* const dstUvBytes = reinterpret_cast<uint8_t*>(dst.uvPlane);
    if (src.width == dst.width && src.height == dst.height) {
        for (uint32_t y = 0; y < dst.height; y++) {
            std::memcpy(dstYBytes + size_t{y} * dst.yStrideBytes, src.data + size_t{y} * src.stride,
                        size_t{dst.width} * 2U);
        }
        for (uint32_t y = 0; y < dst.height / 2U; y++) {
            std::memcpy(dstUvBytes + size_t{y} * dst.uvStrideBytes, srcUv + size_t{y} * srcUvStride,
                        size_t{dst.width} * 2U);
        }
        return true;
    }
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const auto* const sRow =
            reinterpret_cast<const uint16_t*>(src.data + size_t{sy} * src.stride);
        auto* const dRow = reinterpret_cast<uint16_t*>(dstYBytes + size_t{dy} * dst.yStrideBytes);
        for (uint32_t dx = 0; dx < dst.width; dx++) {
            const auto sx = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
            dRow[dx] = sRow[sx];
        }
    }
    const uint32_t cH = dst.height / 2U;
    const uint32_t cW = dst.width / 2U;
    for (uint32_t cy = 0; cy < cH; cy++) {
        const auto sy = static_cast<uint32_t>((uint64_t{cy} * (src.height / 2U)) / cH);
        const auto* const sRow =
            reinterpret_cast<const uint16_t*>(srcUv + size_t{sy} * srcUvStride);
        auto* const dRow = reinterpret_cast<uint16_t*>(dstUvBytes + size_t{cy} * dst.uvStrideBytes);
        for (uint32_t cx = 0; cx < cW; cx++) {
            const auto sx = static_cast<uint32_t>((uint64_t{cx} * (src.width / 2U)) / cW);
            dRow[size_t{cx} * 2U] = sRow[size_t{sx} * 2U];
            dRow[size_t{cx} * 2U + 1U] = sRow[size_t{sx} * 2U + 1U];
        }
    }
    return true;
}

} // namespace

bool convertToP010Bt2020Pq(const PixelSource& src, const P010Dest& dst) noexcept {
    if (dst.yPlane == nullptr || dst.uvPlane == nullptr || dst.width == 0 || dst.height == 0) {
        return false;
    }
    if ((dst.width % 2U) != 0 || (dst.height % 2U) != 0) return false;
    if (dst.yStrideBytes < dst.width * 2U || dst.uvStrideBytes < dst.width * 2U) return false;
    if ((dst.yStrideBytes % 2U) != 0 || (dst.uvStrideBytes % 2U) != 0) return false;

    if (src.drmFormat == FOURCC_P010) { return validP010Source(src) && scaleP010ToP010(src, dst); }
    if (!isSupportedRgbFormat(src.drmFormat) || !validRgbSource(src)) return false;

    auto* const dstYBytes = reinterpret_cast<uint8_t*>(dst.yPlane);
    auto* const dstUvBytes = reinterpret_cast<uint8_t*>(dst.uvPlane);
    for (uint32_t dy = 0; dy < dst.height; dy += 2U) {
        const auto sy0 = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const auto sy1 = static_cast<uint32_t>((uint64_t{dy + 1U} * src.height) / dst.height);
        const uint8_t* const row0 = src.data + size_t{sy0} * src.stride;
        const uint8_t* const row1 = src.data + size_t{sy1} * src.stride;
        auto* const yRow0 = reinterpret_cast<uint16_t*>(dstYBytes + size_t{dy} * dst.yStrideBytes);
        auto* const yRow1 =
            reinterpret_cast<uint16_t*>(dstYBytes + size_t{dy + 1U} * dst.yStrideBytes);
        auto* const uvRow =
            reinterpret_cast<uint16_t*>(dstUvBytes + size_t{dy / 2U} * dst.uvStrideBytes);

        for (uint32_t dx = 0; dx < dst.width; dx += 2U) {
            const auto sx0 = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
            const auto sx1 = static_cast<uint32_t>((uint64_t{dx + 1U} * src.width) / dst.width);
            const RgbFloat c00 = readRgbFloatPixel(row0 + size_t{sx0} * 4U, src.drmFormat);
            const RgbFloat c01 = readRgbFloatPixel(row0 + size_t{sx1} * 4U, src.drmFormat);
            const RgbFloat c10 = readRgbFloatPixel(row1 + size_t{sx0} * 4U, src.drmFormat);
            const RgbFloat c11 = readRgbFloatPixel(row1 + size_t{sx1} * 4U, src.drmFormat);

            yRow0[dx] = static_cast<uint16_t>(rgbToBt2020Limited10Y(c00) << 6U);
            yRow0[dx + 1U] = static_cast<uint16_t>(rgbToBt2020Limited10Y(c01) << 6U);
            yRow1[dx] = static_cast<uint16_t>(rgbToBt2020Limited10Y(c10) << 6U);
            yRow1[dx + 1U] = static_cast<uint16_t>(rgbToBt2020Limited10Y(c11) << 6U);

            const RgbFloat avg{
                (c00.r + c01.r + c10.r + c11.r) * 0.25F,
                (c00.g + c01.g + c10.g + c11.g) * 0.25F,
                (c00.b + c01.b + c10.b + c11.b) * 0.25F,
            };
            const Yuv10 uv = rgbToBt2020PqLimited10(avg);
            uvRow[dx] = uv.p010U();
            uvRow[dx + 1U] = uv.p010V();
        }
    }
    return true;
}

bool convertToNv12Bt709(const PixelSource& src, const Nv12Dest& dst) noexcept {
    if (dst.yPlane == nullptr || dst.uvPlane == nullptr || dst.width == 0 || dst.height == 0) {
        return false;
    }
    if ((dst.width % 2U) != 0 || (dst.height % 2U) != 0) return false;
    if (dst.yStride < dst.width || dst.uvStride < dst.width) return false;

    if (src.drmFormat == FOURCC_NV12) { return validNv12Source(src) && scaleNv12ToNv12(src, dst); }
    if (!isSupportedRgbFormat(src.drmFormat) || !validRgbSource(src)) return false;

    for (uint32_t dy = 0; dy < dst.height; dy += 2U) {
        const auto sy0 = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const auto sy1 = static_cast<uint32_t>((uint64_t{dy + 1U} * src.height) / dst.height);
        const uint8_t* const row0 = src.data + size_t{sy0} * src.stride;
        const uint8_t* const row1 = src.data + size_t{sy1} * src.stride;
        uint8_t* const yRow0 = dst.yPlane + size_t{dy} * dst.yStride;
        uint8_t* const yRow1 = dst.yPlane + size_t{dy + 1U} * dst.yStride;
        uint8_t* const uvRow = dst.uvPlane + size_t{dy / 2U} * dst.uvStride;

        for (uint32_t dx = 0; dx < dst.width; dx += 2U) {
            const auto sx0 = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
            const auto sx1 = static_cast<uint32_t>((uint64_t{dx + 1U} * src.width) / dst.width);
            const Rgb8 c00 = readRgbPixel(row0 + size_t{sx0} * 4U, src.drmFormat);
            const Rgb8 c01 = readRgbPixel(row0 + size_t{sx1} * 4U, src.drmFormat);
            const Rgb8 c10 = readRgbPixel(row1 + size_t{sx0} * 4U, src.drmFormat);
            const Rgb8 c11 = readRgbPixel(row1 + size_t{sx1} * 4U, src.drmFormat);
            yRow0[dx] = bt709Y(c00);
            yRow0[dx + 1U] = bt709Y(c01);
            yRow1[dx] = bt709Y(c10);
            yRow1[dx + 1U] = bt709Y(c11);
            const Rgb8 avg{(c00.r + c01.r + c10.r + c11.r + 2) / 4,
                           (c00.g + c01.g + c10.g + c11.g + 2) / 4,
                           (c00.b + c01.b + c10.b + c11.b + 2) / 4};
            uvRow[dx] = bt709U(avg);
            uvRow[dx + 1U] = bt709V(avg);
        }
    }
    return true;
}

bool convertToI420Bt709(const PixelSource& src, const I420Dest& dst) noexcept {
    if (dst.yPlane == nullptr || dst.uPlane == nullptr || dst.vPlane == nullptr || dst.width == 0 ||
        dst.height == 0) {
        return false;
    }
    if ((dst.width % 2U) != 0 || (dst.height % 2U) != 0) return false;
    if (dst.yStride < dst.width || dst.uStride < dst.width / 2U || dst.vStride < dst.width / 2U) {
        return false;
    }

    if (src.drmFormat == FOURCC_NV12) { return validNv12Source(src) && scaleNv12ToI420(src, dst); }
    if (!isSupportedRgbFormat(src.drmFormat) || !validRgbSource(src)) return false;

    for (uint32_t dy = 0; dy < dst.height; dy += 2U) {
        const auto sy0 = static_cast<uint32_t>((uint64_t{dy} * src.height) / dst.height);
        const auto sy1 = static_cast<uint32_t>((uint64_t{dy + 1U} * src.height) / dst.height);
        const uint8_t* const row0 = src.data + size_t{sy0} * src.stride;
        const uint8_t* const row1 = src.data + size_t{sy1} * src.stride;
        uint8_t* const yRow0 = dst.yPlane + size_t{dy} * dst.yStride;
        uint8_t* const yRow1 = dst.yPlane + size_t{dy + 1U} * dst.yStride;
        uint8_t* const uRow = dst.uPlane + size_t{dy / 2U} * dst.uStride;
        uint8_t* const vRow = dst.vPlane + size_t{dy / 2U} * dst.vStride;

        for (uint32_t dx = 0; dx < dst.width; dx += 2U) {
            const auto sx0 = static_cast<uint32_t>((uint64_t{dx} * src.width) / dst.width);
            const auto sx1 = static_cast<uint32_t>((uint64_t{dx + 1U} * src.width) / dst.width);
            const Rgb8 c00 = readRgbPixel(row0 + size_t{sx0} * 4U, src.drmFormat);
            const Rgb8 c01 = readRgbPixel(row0 + size_t{sx1} * 4U, src.drmFormat);
            const Rgb8 c10 = readRgbPixel(row1 + size_t{sx0} * 4U, src.drmFormat);
            const Rgb8 c11 = readRgbPixel(row1 + size_t{sx1} * 4U, src.drmFormat);
            yRow0[dx] = bt709Y(c00);
            yRow0[dx + 1U] = bt709Y(c01);
            yRow1[dx] = bt709Y(c10);
            yRow1[dx + 1U] = bt709Y(c11);
            const Rgb8 avg{(c00.r + c01.r + c10.r + c11.r + 2) / 4,
                           (c00.g + c01.g + c10.g + c11.g + 2) / 4,
                           (c00.b + c01.b + c10.b + c11.b + 2) / 4};
            uRow[dx / 2U] = bt709U(avg);
            vRow[dx / 2U] = bt709V(avg);
        }
    }
    return true;
}

} // namespace satellite::screen::linuxos
