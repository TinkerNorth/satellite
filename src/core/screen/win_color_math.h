// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure BT.709 limited-range colour conversion, HDR10/scRGB tonemapping, display rotation,
// aspect-fit geometry, and DXGI hardware cursor blending reference math. The D3D11 HLSL
// shaders mirror these equations so the WARP CI render test compares GPU NV12 output
// directly against this CPU reference.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace satellite::screen {

enum class DisplayRotation : uint8_t {
    Identity = 0,
    Rotate90 = 1,
    Rotate180 = 2,
    Rotate270 = 3,
};

enum class CaptureColorSpace : uint8_t {
    SdrBgra8 = 0,
    Hdr10PqBt2020 = 1,
    ScRgbLinearFp16 = 2,
};

enum class CursorShapeKind : uint8_t {
    None = 0,
    Color = 1,
    MaskedColor = 2,
    Monochrome = 3,
};

struct RgbFloat {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

struct Yuv8 {
    uint8_t y = 16;
    uint8_t u = 128;
    uint8_t v = 128;
    bool operator==(const Yuv8&) const = default;
};

struct FitRect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool operator==(const FitRect&) const = default;
};

struct UvCoord {
    float u = 0.0f;
    float v = 0.0f;
};

inline constexpr float BT709_KR = 0.2126f;
inline constexpr float BT709_KG = 0.7152f;
inline constexpr float BT709_KB = 0.0722f;
inline constexpr uint8_t LIMITED_Y_BLACK = 16U;
inline constexpr uint8_t LIMITED_Y_WHITE = 235U;
inline constexpr uint8_t LIMITED_UV_NEUTRAL = 128U;
inline constexpr float DEFAULT_SDR_WHITE_NITS = 203.0f;
inline constexpr float DEFAULT_HDR_PEAK_NITS = 1000.0f;

Yuv8 rgbToBt709Limited(RgbFloat rgb) noexcept;
uint8_t rgbToBt709LimitedY(RgbFloat rgb) noexcept;
void rgbToBt709LimitedUv(RgbFloat rgb, uint8_t& outU, uint8_t& outV) noexcept;

float pqToLinearNits(float pq) noexcept;
RgbFloat bt2020ToBt709Linear(RgbFloat rgb2020) noexcept;
RgbFloat tonemapHdrNitsToSdr(RgbFloat linearBt709Nits, float sdrWhiteNits, float peakNits) noexcept;
RgbFloat hdr10PqToSdr(RgbFloat pqBt2020, float sdrWhiteNits, float peakNits) noexcept;
RgbFloat scRgbToSdr(RgbFloat scRgb, float sdrWhiteNits, float peakNits) noexcept;

FitRect computeFitRect(uint32_t srcWidth, uint32_t srcHeight, DisplayRotation rotation,
                       uint32_t dstWidth, uint32_t dstHeight) noexcept;
UvCoord mapDesktopToSourceUv(float u, float v, DisplayRotation rotation) noexcept;

std::array<uint8_t, 3> blendCursorPixel(std::array<uint8_t, 3> bgRgb, CursorShapeKind kind,
                                        std::array<uint8_t, 4> cursorBgra, uint8_t monoAnd,
                                        uint8_t monoXor) noexcept;

void convertRgb8ToNv12Reference(std::span<const uint8_t> rgb24, uint32_t width, uint32_t height,
                                std::vector<uint8_t>& outY, std::vector<uint8_t>& outUv);

} // namespace satellite::screen
