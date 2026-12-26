// SPDX-License-Identifier: LGPL-3.0-or-later

// Moving NV12 (BT.709 limited range) test picture with a running stopwatch,
// frame index digits, sweep bar and a 32-bit machine-readable barcode.
#pragma once

#include <cstddef>
#include <cstdint>

namespace satellite::screen {

inline constexpr uint32_t PATTERN_MIN_WIDTH = 64U;
inline constexpr uint32_t PATTERN_MIN_HEIGHT = 64U;
inline constexpr uint32_t PATTERN_BARCODE_BITS = 32U;

struct PatternRenderParams {
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint64_t frameIndex = 0ULL;
    uint64_t elapsedMs = 0ULL;
    uint32_t fps = 60U;
};

struct Nv12Surface {
    uint8_t* yPlane = nullptr;
    size_t yStride = 0U;
    uint8_t* uvPlane = nullptr;
    size_t uvStride = 0U;
};

// Renders directly into caller-owned NV12 planes (BT.709 limited range: Y in
// [16, 235], UV in [16, 240]) with zero allocations.
bool renderPatternNv12(const PatternRenderParams& params, const Nv12Surface& dst) noexcept;

// Reads the 32-bit frame id from the bottom barcode band of an NV12 Y plane.
bool decodePatternBarcodeFromY(const uint8_t* yPlane, uint32_t width, uint32_t height,
                               size_t yStride, uint32_t& outFrameId) noexcept;

// Reads the 32-bit frame id from an RGB (bytesPerPixel=3) or RGBA (4) image,
// such as PNG frames decoded by ffmpeg.
bool decodePatternBarcodeFromRgb(const uint8_t* rgb, uint32_t width, uint32_t height,
                                 size_t strideBytes, uint32_t bytesPerPixel,
                                 uint32_t& outFrameId) noexcept;

} // namespace satellite::screen
