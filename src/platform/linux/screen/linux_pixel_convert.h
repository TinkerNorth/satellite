// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure, allocation-free pixel format conversion and downscaling to BT.709
// limited-range 8-bit 4:2:0 (NV12 and I420) for Linux encoders when DMA-BUF
// zero-copy VPP is unavailable (X11 SHM, PipeWire MemFd/MemPtr, OpenH264).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace satellite::screen::linuxos {

// Standard DRM FourCC codes (little-endian ASCII) so no <drm_fourcc.h> header
// is required at compile time.
constexpr uint32_t makeFourCc(char a, char b, char c, char d) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8U) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16U) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24U);
}

inline constexpr uint32_t FOURCC_XRGB8888 = makeFourCc('X', 'R', '2', '4'); // B G R X in memory
inline constexpr uint32_t FOURCC_ARGB8888 = makeFourCc('A', 'R', '2', '4'); // B G R A in memory
inline constexpr uint32_t FOURCC_BGRX8888 = makeFourCc('B', 'X', '2', '4'); // X R G B in memory
inline constexpr uint32_t FOURCC_BGRA8888 = makeFourCc('B', 'A', '2', '4'); // A R G B in memory
inline constexpr uint32_t FOURCC_XBGR8888 = makeFourCc('X', 'B', '2', '4'); // R G B X in memory
inline constexpr uint32_t FOURCC_ABGR8888 = makeFourCc('A', 'B', '2', '4'); // R G B A in memory
inline constexpr uint32_t FOURCC_RGBX8888 = makeFourCc('R', 'X', '2', '4'); // X B G R in memory
inline constexpr uint32_t FOURCC_RGBA8888 = makeFourCc('R', 'A', '2', '4'); // A B G R in memory
inline constexpr uint32_t FOURCC_XRGB2101010 = makeFourCc('X', 'R', '3', '0');
inline constexpr uint32_t FOURCC_ARGB2101010 = makeFourCc('A', 'R', '3', '0');
inline constexpr uint32_t FOURCC_XBGR2101010 = makeFourCc('X', 'B', '3', '0');
inline constexpr uint32_t FOURCC_ABGR2101010 = makeFourCc('A', 'B', '3', '0');
inline constexpr uint32_t FOURCC_NV12 = makeFourCc('N', 'V', '1', '2');
inline constexpr uint32_t FOURCC_P010 = makeFourCc('P', '0', '1', '0');

struct PixelSource {
    const uint8_t* data = nullptr;
    size_t dataSize = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t drmFormat = FOURCC_XRGB8888;
    // Optional second plane for NV12/P010 input.
    const uint8_t* uvData = nullptr;
    uint32_t uvStride = 0;
};

struct Nv12Dest {
    uint8_t* yPlane = nullptr;
    uint32_t yStride = 0;
    uint8_t* uvPlane = nullptr;
    uint32_t uvStride = 0;
    uint32_t width = 0;  // must be even
    uint32_t height = 0; // must be even
};

struct P010Dest {
    uint16_t* yPlane = nullptr;
    uint32_t yStrideBytes = 0; // byte stride (must be >= width * 2 and even)
    uint16_t* uvPlane = nullptr;
    uint32_t uvStrideBytes = 0; // byte stride (must be >= width * 2 and even)
    uint32_t width = 0;         // must be even
    uint32_t height = 0;        // must be even
};

struct I420Dest {
    uint8_t* yPlane = nullptr;
    uint32_t yStride = 0;
    uint8_t* uPlane = nullptr;
    uint32_t uStride = 0;
    uint8_t* vPlane = nullptr;
    uint32_t vStride = 0;
    uint32_t width = 0;  // must be even
    uint32_t height = 0; // must be even
};

// Converts and scales `src` into BT.709 limited-range NV12 (`dst`).
// Returns false on invalid dimensions, unsupported format, or insufficient input.
bool convertToNv12Bt709(const PixelSource& src, const Nv12Dest& dst) noexcept;

// Converts and scales `src` (10-bit RGB2101010, 8-bit RGB, or P010) into
// BT.2020 PQ limited-range 10-bit P010 (`dst`, values in upper 10 bits of uint16_t).
bool convertToP010Bt2020Pq(const PixelSource& src, const P010Dest& dst) noexcept;

// Converts and scales `src` into BT.709 limited-range I420 (`dst`).
bool convertToI420Bt709(const PixelSource& src, const I420Dest& dst) noexcept;

} // namespace satellite::screen::linuxos
