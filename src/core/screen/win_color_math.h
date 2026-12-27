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

struct Yuv10 {
    uint16_t y = 64U;
    uint16_t u = 512U;
    uint16_t v = 512U;
    bool operator==(const Yuv10&) const = default;

    // DXGI_FORMAT_P010 places the 10-bit code value in the upper 10 bits of uint16_t.
    constexpr uint16_t p010Y() const noexcept { return static_cast<uint16_t>(y << 6U); }
    constexpr uint16_t p010U() const noexcept { return static_cast<uint16_t>(u << 6U); }
    constexpr uint16_t p010V() const noexcept { return static_cast<uint16_t>(v << 6U); }
};

// SMPTE ST 2086 mastering display colour volume + CTA-861.3 content light level.
// Chromaticity coordinates are in units of 0.00002 (G, B, R order per H.265 SEI 137
// and AV1 METADATA_TYPE_HDR_MDCV); luminances in units of 0.0001 cd/m^2.
struct Hdr10MasteringMetadata {
    uint16_t displayPrimariesX[3] = {17000U, 6550U, 35400U}; // BT.2020 G, B, R
    uint16_t displayPrimariesY[3] = {39850U, 2300U, 14600U};
    uint16_t whitePointX = 15635U;                // D65 (0.3127 / 0.00002)
    uint16_t whitePointY = 16450U;                // D65 (0.3290 / 0.00002)
    uint32_t maxMasteringLuminance = 10'000'000U; // 1000.0 nits
    uint32_t minMasteringLuminance = 50U;         // 0.005 nits
    uint16_t maxContentLightLevel = 1000U;        // MaxCLL (nits)
    uint16_t maxFrameAverageLightLevel = 400U;    // MaxFALL (nits)
    bool operator==(const Hdr10MasteringMetadata&) const = default;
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
inline constexpr float BT2020_KR = 0.2627f;
inline constexpr float BT2020_KG = 0.6780f;
inline constexpr float BT2020_KB = 0.0593f;
inline constexpr uint8_t LIMITED_Y_BLACK = 16U;
inline constexpr uint8_t LIMITED_Y_WHITE = 235U;
inline constexpr uint8_t LIMITED_UV_NEUTRAL = 128U;
inline constexpr uint16_t LIMITED_Y10_BLACK = 64U;
inline constexpr uint16_t LIMITED_Y10_WHITE = 940U;
inline constexpr uint16_t LIMITED_UV10_MIN = 64U;
inline constexpr uint16_t LIMITED_UV10_MAX = 960U;
inline constexpr uint16_t LIMITED_UV10_NEUTRAL = 512U;
inline constexpr float DEFAULT_SDR_WHITE_NITS = 203.0f;
inline constexpr float DEFAULT_HDR_PEAK_NITS = 1000.0f;

Yuv8 rgbToBt709Limited(RgbFloat rgb) noexcept;
uint8_t rgbToBt709LimitedY(RgbFloat rgb) noexcept;
void rgbToBt709LimitedUv(RgbFloat rgb, uint8_t& outU, uint8_t& outV) noexcept;

float pqToLinearNits(float pq) noexcept;
float linearNitsToPq(float nits) noexcept;
RgbFloat bt2020ToBt709Linear(RgbFloat rgb2020) noexcept;
RgbFloat bt709ToBt2020Linear(RgbFloat rgb709) noexcept;
RgbFloat tonemapHdrNitsToSdr(RgbFloat linearBt709Nits, float sdrWhiteNits, float peakNits) noexcept;
RgbFloat hdr10PqToSdr(RgbFloat pqBt2020, float sdrWhiteNits, float peakNits) noexcept;
RgbFloat scRgbToSdr(RgbFloat scRgb, float sdrWhiteNits, float peakNits) noexcept;

// HDR10 10-bit BT.2020 PQ limited-range YCbCr conversion (Y: 64..940, UV: 64..960).
uint16_t rgbToBt2020Limited10Y(RgbFloat pqBt2020) noexcept;
void rgbToBt2020Limited10Uv(RgbFloat pqBt2020, uint16_t& outU, uint16_t& outV) noexcept;
Yuv10 rgbToBt2020PqLimited10(RgbFloat pqBt2020) noexcept;
Yuv10 scRgbToBt2020PqLimited10(RgbFloat scRgb) noexcept;

void convertPqRgbFloatToP010Reference(std::span<const RgbFloat> pqRgb, uint32_t width,
                                      uint32_t height, std::vector<uint16_t>& outY,
                                      std::vector<uint16_t>& outUv);

FitRect computeFitRect(uint32_t srcWidth, uint32_t srcHeight, DisplayRotation rotation,
                       uint32_t dstWidth, uint32_t dstHeight) noexcept;
UvCoord mapDesktopToSourceUv(float u, float v, DisplayRotation rotation) noexcept;

std::array<uint8_t, 3> blendCursorPixel(std::array<uint8_t, 3> bgRgb, CursorShapeKind kind,
                                        std::array<uint8_t, 4> cursorBgra, uint8_t monoAnd,
                                        uint8_t monoXor) noexcept;

void convertRgb8ToNv12Reference(std::span<const uint8_t> rgb24, uint32_t width, uint32_t height,
                                std::vector<uint8_t>& outY, std::vector<uint8_t>& outUv);

} // namespace satellite::screen
