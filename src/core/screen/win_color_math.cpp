// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_color_math.h"

#include "core/bits.h"

#include <algorithm>
#include <cmath>

namespace satellite::screen {

namespace {

// ITU-R BT.709 limited-range matrix constants (identical to HLSL shader constants).
constexpr float CB_R = -0.114572106f;
constexpr float CB_G = -0.385427894f;
constexpr float CB_B = 0.5f;
constexpr float CR_R = 0.5f;
constexpr float CR_G = -0.454152908f;
constexpr float CR_B = -0.045847092f;

// ITU-R BT.2020 NCL limited-range matrix constants (matching HLSL P010 shader).
constexpr float BT2020_CB_R = -0.139630062f;
constexpr float BT2020_CB_G = -0.360369938f;
constexpr float BT2020_CB_B = 0.5f;
constexpr float BT2020_CR_R = 0.5f;
constexpr float BT2020_CR_G = -0.459785705f;
constexpr float BT2020_CR_B = -0.040214295f;

// SMPTE ST.2084 PQ EOTF/OETF constants.
constexpr float PQ_M1 = 2610.0f / 16384.0f;
constexpr float PQ_M2 = (2523.0f / 4096.0f) * 128.0f;
constexpr float PQ_C1 = 3424.0f / 4096.0f;
constexpr float PQ_C2 = (2413.0f / 4096.0f) * 32.0f;
constexpr float PQ_C3 = (2392.0f / 4096.0f) * 32.0f;
constexpr float PQ_MAX_NITS = 10000.0f;
constexpr float SCRGB_WHITE_NITS = 80.0f;

float clamp01(float value) noexcept { return std::clamp(value, 0.0f, 1.0f); }

uint8_t roundClamp(float value, uint8_t low, uint8_t high) noexcept {
    const float clamped = std::clamp(value, static_cast<float>(low), static_cast<float>(high));
    return static_cast<uint8_t>(std::lround(clamped));
}

uint16_t roundClamp10(float value, uint16_t low, uint16_t high) noexcept {
    const float clamped = std::clamp(value, static_cast<float>(low), static_cast<float>(high));
    return static_cast<uint16_t>(std::lround(clamped));
}

float linearToSrgb(float linear) noexcept {
    const float x = clamp01(linear);
    if (x <= 0.0031308f) return x * 12.92f;
    return 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

uint32_t floorEven(uint32_t value) noexcept { return value >= 2U ? (value & ~1U) : value; }

RgbFloat sampleRgb8(std::span<const uint8_t> rgb24, uint32_t width, uint32_t height, uint32_t x,
                    uint32_t y) noexcept {
    const uint32_t cx = std::min(x, width - 1U);
    const uint32_t cy = std::min(y, height - 1U);
    const size_t offset = (static_cast<size_t>(cy) * width + cx) * 3U;
    constexpr float INV255 = 1.0f / 255.0f;
    return {static_cast<float>(rgb24[offset]) * INV255,
            static_cast<float>(rgb24[offset + 1U]) * INV255,
            static_cast<float>(rgb24[offset + 2U]) * INV255};
}

} // namespace

uint8_t rgbToBt709LimitedY(RgbFloat rgb) noexcept {
    const float r = clamp01(rgb.r);
    const float g = clamp01(rgb.g);
    const float b = clamp01(rgb.b);
    const float luma = BT709_KR * r + BT709_KG * g + BT709_KB * b;
    return roundClamp(16.0f + 219.0f * luma, LIMITED_Y_BLACK, LIMITED_Y_WHITE);
}

void rgbToBt709LimitedUv(RgbFloat rgb, uint8_t& outU, uint8_t& outV) noexcept {
    const float r = clamp01(rgb.r);
    const float g = clamp01(rgb.g);
    const float b = clamp01(rgb.b);
    const float cb = CB_R * r + CB_G * g + CB_B * b;
    const float cr = CR_R * r + CR_G * g + CR_B * b;
    outU = roundClamp(128.0f + 224.0f * cb, 16U, 240U);
    outV = roundClamp(128.0f + 224.0f * cr, 16U, 240U);
}

Yuv8 rgbToBt709Limited(RgbFloat rgb) noexcept {
    Yuv8 out;
    out.y = rgbToBt709LimitedY(rgb);
    rgbToBt709LimitedUv(rgb, out.u, out.v);
    return out;
}

float pqToLinearNits(float pq) noexcept {
    const float v = clamp01(pq);
    if (v <= 0.0f) return 0.0f;
    const float p = std::pow(v, 1.0f / PQ_M2);
    const float num = std::max(p - PQ_C1, 0.0f);
    const float den = std::max(PQ_C2 - PQ_C3 * p, 1e-6f);
    return std::pow(num / den, 1.0f / PQ_M1) * PQ_MAX_NITS;
}

float linearNitsToPq(float nits) noexcept {
    const float y = clamp01(nits / PQ_MAX_NITS);
    if (y <= 0.0f) return 0.0f;
    const float yp = std::pow(y, PQ_M1);
    const float num = PQ_C1 + PQ_C2 * yp;
    const float den = 1.0f + PQ_C3 * yp;
    return clamp01(std::pow(num / den, PQ_M2));
}

RgbFloat bt2020ToBt709Linear(RgbFloat rgb2020) noexcept {
    const float r = 1.6604910f * rgb2020.r - 0.5876411f * rgb2020.g - 0.0728499f * rgb2020.b;
    const float g = -0.1245505f * rgb2020.r + 1.1328999f * rgb2020.g - 0.0083494f * rgb2020.b;
    const float b = -0.0181508f * rgb2020.r - 0.1005789f * rgb2020.g + 1.1187297f * rgb2020.b;
    return {std::max(r, 0.0f), std::max(g, 0.0f), std::max(b, 0.0f)};
}

RgbFloat bt709ToBt2020Linear(RgbFloat rgb709) noexcept {
    const float r = 0.6274040f * rgb709.r + 0.3292820f * rgb709.g + 0.0433136f * rgb709.b;
    const float g = 0.0690970f * rgb709.r + 0.9195400f * rgb709.g + 0.0113612f * rgb709.b;
    const float b = 0.0163916f * rgb709.r + 0.0880132f * rgb709.g + 0.8955950f * rgb709.b;
    return {std::max(r, 0.0f), std::max(g, 0.0f), std::max(b, 0.0f)};
}

uint16_t rgbToBt2020Limited10Y(RgbFloat pqBt2020) noexcept {
    const float r = clamp01(pqBt2020.r);
    const float g = clamp01(pqBt2020.g);
    const float b = clamp01(pqBt2020.b);
    const float luma = BT2020_KR * r + BT2020_KG * g + BT2020_KB * b;
    return roundClamp10(64.0f + 876.0f * luma, LIMITED_Y10_BLACK, LIMITED_Y10_WHITE);
}

void rgbToBt2020Limited10Uv(RgbFloat pqBt2020, uint16_t& outU, uint16_t& outV) noexcept {
    const float r = clamp01(pqBt2020.r);
    const float g = clamp01(pqBt2020.g);
    const float b = clamp01(pqBt2020.b);
    const float cb = BT2020_CB_R * r + BT2020_CB_G * g + BT2020_CB_B * b;
    const float cr = BT2020_CR_R * r + BT2020_CR_G * g + BT2020_CR_B * b;
    outU = roundClamp10(512.0f + 896.0f * cb, LIMITED_UV10_MIN, LIMITED_UV10_MAX);
    outV = roundClamp10(512.0f + 896.0f * cr, LIMITED_UV10_MIN, LIMITED_UV10_MAX);
}

Yuv10 rgbToBt2020PqLimited10(RgbFloat pqBt2020) noexcept {
    Yuv10 out;
    out.y = rgbToBt2020Limited10Y(pqBt2020);
    rgbToBt2020Limited10Uv(pqBt2020, out.u, out.v);
    return out;
}

Yuv10 scRgbToBt2020PqLimited10(RgbFloat scRgb) noexcept {
    const RgbFloat linear709Nits = {std::max(scRgb.r, 0.0f) * SCRGB_WHITE_NITS,
                                    std::max(scRgb.g, 0.0f) * SCRGB_WHITE_NITS,
                                    std::max(scRgb.b, 0.0f) * SCRGB_WHITE_NITS};
    const RgbFloat linear2020Nits = bt709ToBt2020Linear(linear709Nits);
    const RgbFloat pq = {linearNitsToPq(linear2020Nits.r), linearNitsToPq(linear2020Nits.g),
                         linearNitsToPq(linear2020Nits.b)};
    return rgbToBt2020PqLimited10(pq);
}

void convertPqRgbFloatToP010Reference(std::span<const RgbFloat> pqRgb, uint32_t width,
                                      uint32_t height, std::vector<uint16_t>& outY,
                                      std::vector<uint16_t>& outUv) {
    outY.clear();
    outUv.clear();
    if (width < 2U || height < 2U || (width % 2U) != 0U || (height % 2U) != 0U) return;
    if (pqRgb.size() < static_cast<size_t>(width) * height) return;

    const auto sample = [&](uint32_t x, uint32_t y) noexcept -> RgbFloat {
        const uint32_t cx = std::min(x, width - 1U);
        const uint32_t cy = std::min(y, height - 1U);
        return pqRgb[static_cast<size_t>(cy) * width + cx];
    };

    outY.resize(static_cast<size_t>(width) * height);
    outUv.resize(static_cast<size_t>(width) * height / 2U);

    for (uint32_t y = 0U; y < height; ++y) {
        for (uint32_t x = 0U; x < width; ++x) {
            const uint16_t y10 = rgbToBt2020Limited10Y(sample(x, y));
            outY[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(y10 << 6U);
        }
    }

    const uint32_t chromaW = width / 2U;
    const uint32_t chromaH = height / 2U;
    for (uint32_t v = 0U; v < chromaH; ++v) {
        const uint32_t y0 = v * 2U;
        const uint32_t y1 = y0 + 1U;
        for (uint32_t u = 0U; u < chromaW; ++u) {
            const uint32_t xc = u * 2U;
            const uint32_t xl = xc > 0U ? xc - 1U : 0U;
            const uint32_t xr = std::min(xc + 1U, width - 1U);
            const RgbFloat t0 = sample(xl, y0);
            const RgbFloat t1 = sample(xc, y0);
            const RgbFloat t2 = sample(xr, y0);
            const RgbFloat b0 = sample(xl, y1);
            const RgbFloat b1 = sample(xc, y1);
            const RgbFloat b2 = sample(xr, y1);
            const RgbFloat avg = {
                0.125f * (t0.r + t2.r + b0.r + b2.r) + 0.25f * (t1.r + b1.r),
                0.125f * (t0.g + t2.g + b0.g + b2.g) + 0.25f * (t1.g + b1.g),
                0.125f * (t0.b + t2.b + b0.b + b2.b) + 0.25f * (t1.b + b1.b),
            };
            uint16_t u10 = LIMITED_UV10_NEUTRAL;
            uint16_t v10 = LIMITED_UV10_NEUTRAL;
            rgbToBt2020Limited10Uv(avg, u10, v10);
            const size_t uvIdx = (static_cast<size_t>(v) * chromaW + u) * 2U;
            outUv[uvIdx] = static_cast<uint16_t>(u10 << 6U);
            outUv[uvIdx + 1U] = static_cast<uint16_t>(v10 << 6U);
        }
    }
}

RgbFloat tonemapHdrNitsToSdr(RgbFloat linearBt709Nits, float sdrWhiteNits,
                             float peakNits) noexcept {
    const float white = std::max(sdrWhiteNits, 1.0f);
    const float maxRel = std::max(peakNits / white, 1.0f);
    const float r = std::max(linearBt709Nits.r, 0.0f) / white;
    const float g = std::max(linearBt709Nits.g, 0.0f) / white;
    const float b = std::max(linearBt709Nits.b, 0.0f) / white;
    const float lum = BT709_KR * r + BT709_KG * g + BT709_KB * b;
    if (lum <= 1e-6f) return {0.0f, 0.0f, 0.0f};
    // C1-continuous knee shoulder: preserves SDR luminance 1:1 up to 0.75 linear, then
    // compresses [0.75, maxRel] smoothly onto [0.75, 1.0] so desktop white stays crisp.
    constexpr float KNEE = 0.75f;
    constexpr float HEADROOM = 1.0f - KNEE;
    float mapped = lum;
    if (lum > KNEE) {
        const float t = (lum - KNEE) / HEADROOM;
        const float tMax = std::max((maxRel - KNEE) / HEADROOM, 1.0f);
        const float shoulder = (t * (1.0f + t / (tMax * tMax))) / (1.0f + t);
        mapped = KNEE + HEADROOM * clamp01(shoulder);
    }
    const float scale = mapped / lum;
    return {linearToSrgb(r * scale), linearToSrgb(g * scale), linearToSrgb(b * scale)};
}

RgbFloat hdr10PqToSdr(RgbFloat pqBt2020, float sdrWhiteNits, float peakNits) noexcept {
    const RgbFloat linear2020 = {pqToLinearNits(pqBt2020.r), pqToLinearNits(pqBt2020.g),
                                 pqToLinearNits(pqBt2020.b)};
    return tonemapHdrNitsToSdr(bt2020ToBt709Linear(linear2020), sdrWhiteNits, peakNits);
}

RgbFloat scRgbToSdr(RgbFloat scRgb, float sdrWhiteNits, float peakNits) noexcept {
    const RgbFloat nits = {std::max(scRgb.r, 0.0f) * SCRGB_WHITE_NITS,
                           std::max(scRgb.g, 0.0f) * SCRGB_WHITE_NITS,
                           std::max(scRgb.b, 0.0f) * SCRGB_WHITE_NITS};
    return tonemapHdrNitsToSdr(nits, sdrWhiteNits, peakNits);
}

FitRect computeFitRect(uint32_t srcWidth, uint32_t srcHeight, DisplayRotation rotation,
                       uint32_t dstWidth, uint32_t dstHeight) noexcept {
    if (srcWidth == 0U || srcHeight == 0U || dstWidth == 0U || dstHeight == 0U) return {};
    const bool swapped =
        rotation == DisplayRotation::Rotate90 || rotation == DisplayRotation::Rotate270;
    const uint64_t logicalW = swapped ? srcHeight : srcWidth;
    const uint64_t logicalH = swapped ? srcWidth : srcHeight;
    uint32_t fitW = dstWidth;
    uint32_t fitH = dstHeight;
    if (logicalW * dstHeight > logicalH * dstWidth) {
        fitW = dstWidth;
        fitH = static_cast<uint32_t>((logicalH * dstWidth + logicalW / 2U) / logicalW);
    } else if (logicalW * dstHeight < logicalH * dstWidth) {
        fitH = dstHeight;
        fitW = static_cast<uint32_t>((logicalW * dstHeight + logicalH / 2U) / logicalH);
    }
    fitW = std::max(2U, std::min(floorEven(fitW), dstWidth));
    fitH = std::max(2U, std::min(floorEven(fitH), dstHeight));
    const uint32_t x = floorEven((dstWidth - fitW) / 2U);
    const uint32_t y = floorEven((dstHeight - fitH) / 2U);
    return {x, y, fitW, fitH};
}

UvCoord mapDesktopToSourceUv(float u, float v, DisplayRotation rotation) noexcept {
    switch (rotation) {
    case DisplayRotation::Identity:
        return {u, v};
    case DisplayRotation::Rotate90:
        return {v, 1.0f - u};
    case DisplayRotation::Rotate180:
        return {1.0f - u, 1.0f - v};
    case DisplayRotation::Rotate270:
        return {1.0f - v, u};
    }
    return {u, v};
}

std::array<uint8_t, 3> blendCursorPixel(std::array<uint8_t, 3> bgRgb, CursorShapeKind kind,
                                        std::array<uint8_t, 4> cursorBgra, uint8_t monoAnd,
                                        uint8_t monoXor) noexcept {
    const uint32_t bgR = bits::u32(bgRgb[0]);
    const uint32_t bgG = bits::u32(bgRgb[1]);
    const uint32_t bgB = bits::u32(bgRgb[2]);
    const uint32_t curB = bits::u32(cursorBgra[0]);
    const uint32_t curG = bits::u32(cursorBgra[1]);
    const uint32_t curR = bits::u32(cursorBgra[2]);
    const uint32_t curA = bits::u32(cursorBgra[3]);

    switch (kind) {
    case CursorShapeKind::None:
        return bgRgb;
    case CursorShapeKind::Color: {
        const uint32_t invA = 255U - curA;
        return {
            bits::lowByte((curR * curA + bgR * invA + 127U) / 255U),
            bits::lowByte((curG * curA + bgG * invA + 127U) / 255U),
            bits::lowByte((curB * curA + bgB * invA + 127U) / 255U),
        };
    }
    case CursorShapeKind::MaskedColor:
        if (curA == 0U) return {bits::lowByte(curR), bits::lowByte(curG), bits::lowByte(curB)};
        return {
            bits::lowByte(bgR ^ curR),
            bits::lowByte(bgG ^ curG),
            bits::lowByte(bgB ^ curB),
        };
    case CursorShapeKind::Monochrome: {
        const uint32_t andMask = bits::u32(monoAnd);
        const uint32_t xorMask = bits::u32(monoXor);
        return {
            bits::lowByte((bgR & andMask) ^ xorMask),
            bits::lowByte((bgG & andMask) ^ xorMask),
            bits::lowByte((bgB & andMask) ^ xorMask),
        };
    }
    }
    return bgRgb;
}

void convertRgb8ToNv12Reference(std::span<const uint8_t> rgb24, uint32_t width, uint32_t height,
                                std::vector<uint8_t>& outY, std::vector<uint8_t>& outUv) {
    outY.clear();
    outUv.clear();
    if (width < 2U || height < 2U || (width % 2U) != 0U || (height % 2U) != 0U) return;
    if (rgb24.size() < static_cast<size_t>(width) * height * 3U) return;

    outY.resize(static_cast<size_t>(width) * height);
    outUv.resize(static_cast<size_t>(width) * height / 2U);

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            outY[static_cast<size_t>(y) * width + x] =
                rgbToBt709LimitedY(sampleRgb8(rgb24, width, height, x, y));
        }
    }

    // H.264/HEVC chroma_sample_loc_type=0: horizontally co-sited at 2u with 1-2-1 filter,
    // vertically centered between 2v and 2v+1.
    const uint32_t chromaW = width / 2U;
    const uint32_t chromaH = height / 2U;
    for (uint32_t v = 0; v < chromaH; v++) {
        const uint32_t y0 = v * 2U;
        const uint32_t y1 = y0 + 1U;
        for (uint32_t u = 0; u < chromaW; u++) {
            const uint32_t xc = u * 2U;
            const uint32_t xl = xc > 0U ? xc - 1U : 0U;
            const uint32_t xr = std::min(xc + 1U, width - 1U);
            const RgbFloat t0 = sampleRgb8(rgb24, width, height, xl, y0);
            const RgbFloat t1 = sampleRgb8(rgb24, width, height, xc, y0);
            const RgbFloat t2 = sampleRgb8(rgb24, width, height, xr, y0);
            const RgbFloat b0 = sampleRgb8(rgb24, width, height, xl, y1);
            const RgbFloat b1 = sampleRgb8(rgb24, width, height, xc, y1);
            const RgbFloat b2 = sampleRgb8(rgb24, width, height, xr, y1);
            const RgbFloat avg = {
                0.125f * (t0.r + t2.r + b0.r + b2.r) + 0.25f * (t1.r + b1.r),
                0.125f * (t0.g + t2.g + b0.g + b2.g) + 0.25f * (t1.g + b1.g),
                0.125f * (t0.b + t2.b + b0.b + b2.b) + 0.25f * (t1.b + b1.b),
            };
            const size_t uvIdx = (static_cast<size_t>(v) * chromaW + u) * 2U;
            rgbToBt709LimitedUv(avg, outUv[uvIdx], outUv[uvIdx + 1U]);
        }
    }
}

} // namespace satellite::screen
