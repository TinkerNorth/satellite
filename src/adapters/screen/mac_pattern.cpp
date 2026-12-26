// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_pattern.h"

#include "core/bits.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace satellite::screen {

namespace {

// BT.709 limited-range YCbCr triples (Y in [16, 235], Cb/Cr in [16, 240]).
struct YuvColor {
    uint8_t y;
    uint8_t u;
    uint8_t v;
};

constexpr YuvColor BG_COLOR{32U, 132U, 124U};
constexpr YuvColor BORDER_COLOR{72U, 137U, 121U};
constexpr YuvColor SEG_ON_TIME{226U, 126U, 123U};
constexpr YuvColor SEG_ON_FRAME{196U, 66U, 159U};
constexpr YuvColor SEG_OFF{44U, 134U, 123U};
constexpr YuvColor SWEEP_TRACK{52U, 135U, 122U};
constexpr YuvColor SWEEP_BAR{184U, 165U, 71U};
constexpr YuvColor PARITY_EVEN{107U, 108U, 211U};
constexpr YuvColor PARITY_ODD{184U, 95U, 68U};
constexpr YuvColor BARCODE_ONE{235U, 128U, 128U};
constexpr YuvColor BARCODE_ZERO{16U, 128U, 128U};

// Standard 75%-style BT.709 limited-range color calibration bars.
constexpr std::array<YuvColor, 8> COLOR_BARS{{
    {235U, 128U, 128U},
    {219U, 16U, 138U},
    {188U, 154U, 16U},
    {173U, 42U, 26U},
    {78U, 214U, 230U},
    {63U, 102U, 240U},
    {32U, 240U, 118U},
    {16U, 128U, 128U},
}};

// Bit order: 0=top, 1=upper-right, 2=lower-right, 3=bottom, 4=lower-left, 5=upper-left, 6=mid.
constexpr std::array<uint8_t, 10> SEVEN_SEG_DIGITS{{
    0x3FU,
    0x06U,
    0x5BU,
    0x4FU,
    0x66U,
    0x6DU,
    0x7DU,
    0x07U,
    0x7FU,
    0x6FU,
}};

constexpr uint32_t SEG_TOP = 0x01U;
constexpr uint32_t SEG_UPPER_RIGHT = 0x02U;
constexpr uint32_t SEG_LOWER_RIGHT = 0x04U;
constexpr uint32_t SEG_BOTTOM = 0x08U;
constexpr uint32_t SEG_LOWER_LEFT = 0x10U;
constexpr uint32_t SEG_UPPER_LEFT = 0x20U;
constexpr uint32_t SEG_MIDDLE = 0x40U;

constexpr uint32_t BARCODE_LUMA_THRESHOLD = 126U;

struct Nv12Canvas {
    Nv12Surface surface;
    uint32_t width = 0U;
    uint32_t height = 0U;
};

void fillRect(const Nv12Canvas& canvas, uint32_t x0, uint32_t y0, uint32_t rectW, uint32_t rectH,
              YuvColor color) noexcept {
    if (x0 >= canvas.width || y0 >= canvas.height || rectW == 0U || rectH == 0U) return;
    const uint32_t x1 = std::min(canvas.width, x0 + rectW);
    const uint32_t y1 = std::min(canvas.height, y0 + rectH);
    const auto yCount = static_cast<size_t>(x1 - x0);
    for (uint32_t y = y0; y < y1; ++y) {
        uint8_t* const row =
            canvas.surface.yPlane + static_cast<size_t>(y) * canvas.surface.yStride;
        std::memset(row + x0, color.y, yCount);
    }

    const uint32_t cx0 = x0 / 2U;
    const uint32_t cx1 = std::min(canvas.width / 2U, (x1 + 1U) / 2U);
    const uint32_t cy0 = y0 / 2U;
    const uint32_t cy1 = std::min(canvas.height / 2U, (y1 + 1U) / 2U);
    for (uint32_t cy = cy0; cy < cy1; ++cy) {
        uint8_t* const row =
            canvas.surface.uvPlane + static_cast<size_t>(cy) * canvas.surface.uvStride;
        for (uint32_t cx = cx0; cx < cx1; ++cx) {
            const size_t off = static_cast<size_t>(cx) * 2U;
            row[off] = color.u;
            row[off + 1U] = color.v;
        }
    }
}

YuvColor segmentColor(uint32_t mask, uint32_t bit, YuvColor onColor) noexcept {
    return bits::anySet(mask, bit) ? onColor : SEG_OFF;
}

void drawSevenSegmentDigit(const Nv12Canvas& canvas, uint32_t x, uint32_t y, uint32_t digitW,
                           uint32_t digitH, uint32_t digit, YuvColor onColor) noexcept {
    const uint32_t mask = bits::u32(SEVEN_SEG_DIGITS[digit % 10U]);
    const uint32_t thick = std::max(2U, std::min(digitW / 5U, digitH / 9U));
    const uint32_t halfH = digitH / 2U;
    const uint32_t innerW = (digitW > 2U * thick) ? (digitW - 2U * thick) : thick;
    const uint32_t upperV = (halfH > thick) ? (halfH - thick) : thick;
    const uint32_t lowerV = (digitH > halfH + thick) ? (digitH - halfH - thick) : thick;

    fillRect(canvas, x + thick, y, innerW, thick, segmentColor(mask, SEG_TOP, onColor));
    fillRect(canvas, x + digitW - thick, y + thick, thick, upperV,
             segmentColor(mask, SEG_UPPER_RIGHT, onColor));
    fillRect(canvas, x + digitW - thick, y + halfH + (thick / 2U), thick, lowerV,
             segmentColor(mask, SEG_LOWER_RIGHT, onColor));
    fillRect(canvas, x + thick, y + digitH - thick, innerW, thick,
             segmentColor(mask, SEG_BOTTOM, onColor));
    fillRect(canvas, x, y + halfH + (thick / 2U), thick, lowerV,
             segmentColor(mask, SEG_LOWER_LEFT, onColor));
    fillRect(canvas, x, y + thick, thick, upperV, segmentColor(mask, SEG_UPPER_LEFT, onColor));
    fillRect(canvas, x + thick, y + halfH - (thick / 2U), innerW, thick,
             segmentColor(mask, SEG_MIDDLE, onColor));
}

void drawColorCalibrationStrip(const Nv12Canvas& canvas) noexcept {
    const uint32_t barH = std::max(4U, canvas.height / 24U);
    const auto count = static_cast<uint32_t>(COLOR_BARS.size());
    for (uint32_t i = 0U; i < count; ++i) {
        const uint32_t x0 = (i * canvas.width) / count;
        const uint32_t x1 = ((i + 1U) * canvas.width) / count;
        fillRect(canvas, x0, 0U, x1 - x0, barH, COLOR_BARS[i]);
    }
}

void drawStopwatchDigits(const Nv12Canvas& canvas, uint64_t elapsedMs) noexcept {
    const uint64_t totalSeconds = elapsedMs / 1000ULL;
    const auto minutes = static_cast<uint32_t>((totalSeconds / 60ULL) % 100ULL);
    const auto seconds = static_cast<uint32_t>(totalSeconds % 60ULL);
    const auto millis = static_cast<uint32_t>(elapsedMs % 1000ULL);

    const std::array<uint32_t, 7> digits{{
        minutes / 10U,
        minutes % 10U,
        seconds / 10U,
        seconds % 10U,
        millis / 100U,
        (millis / 10U) % 10U,
        millis % 10U,
    }};

    const uint32_t marginX = canvas.width / 16U;
    const uint32_t availW = canvas.width - 2U * marginX;
    constexpr uint32_t SLOT_COUNT = 9U;
    const uint32_t slotW = std::max(4U, availW / SLOT_COUNT);
    const uint32_t gap = std::max(1U, slotW / 6U);
    const uint32_t digitW = (slotW > gap) ? (slotW - gap) : slotW;
    const uint32_t digitH = std::max(14U, std::min((canvas.height * 3U) / 10U, digitW * 2U));
    const uint32_t totalW = SLOT_COUNT * slotW - gap;
    const uint32_t startX = (canvas.width > totalW) ? ((canvas.width - totalW) / 2U) : 0U;
    const uint32_t startY = (canvas.height * 12U) / 100U;
    const uint32_t dotSize = std::max(2U, digitW / 4U);

    drawSevenSegmentDigit(canvas, startX + 0U * slotW, startY, digitW, digitH, digits[0],
                          SEG_ON_TIME);
    drawSevenSegmentDigit(canvas, startX + 1U * slotW, startY, digitW, digitH, digits[1],
                          SEG_ON_TIME);

    const uint32_t colonX = startX + 2U * slotW + (digitW - dotSize) / 2U;
    fillRect(canvas, colonX, startY + digitH / 4U, dotSize, dotSize, SEG_ON_TIME);
    fillRect(canvas, colonX, startY + (digitH * 3U) / 4U - dotSize, dotSize, dotSize, SEG_ON_TIME);

    drawSevenSegmentDigit(canvas, startX + 3U * slotW, startY, digitW, digitH, digits[2],
                          SEG_ON_TIME);
    drawSevenSegmentDigit(canvas, startX + 4U * slotW, startY, digitW, digitH, digits[3],
                          SEG_ON_TIME);

    const uint32_t dotX = startX + 5U * slotW + (digitW - dotSize) / 2U;
    fillRect(canvas, dotX, startY + digitH - dotSize, dotSize, dotSize, SEG_ON_TIME);

    drawSevenSegmentDigit(canvas, startX + 6U * slotW, startY, digitW, digitH, digits[4],
                          SEG_ON_TIME);
    drawSevenSegmentDigit(canvas, startX + 7U * slotW, startY, digitW, digitH, digits[5],
                          SEG_ON_TIME);
    drawSevenSegmentDigit(canvas, startX + 8U * slotW, startY, digitW, digitH, digits[6],
                          SEG_ON_TIME);
}

void drawFrameIndexDigits(const Nv12Canvas& canvas, uint64_t frameIndex) noexcept {
    const auto wrapped = static_cast<uint32_t>(frameIndex % 1000000ULL);
    const std::array<uint32_t, 6> digits{{
        (wrapped / 100000U) % 10U,
        (wrapped / 10000U) % 10U,
        (wrapped / 1000U) % 10U,
        (wrapped / 100U) % 10U,
        (wrapped / 10U) % 10U,
        wrapped % 10U,
    }};

    const uint32_t marginX = canvas.width / 6U;
    const uint32_t availW = canvas.width - 2U * marginX;
    const uint32_t slotW = std::max(4U, availW / 6U);
    const uint32_t gap = std::max(1U, slotW / 6U);
    const uint32_t digitW = (slotW > gap) ? (slotW - gap) : slotW;
    const uint32_t digitH = std::max(10U, std::min(canvas.height / 5U, digitW * 2U));
    const uint32_t totalW = 6U * slotW - gap;
    const uint32_t startX = (canvas.width > totalW) ? ((canvas.width - totalW) / 2U) : 0U;
    const uint32_t startY = (canvas.height * 47U) / 100U;

    for (uint32_t i = 0U; i < 6U; ++i) {
        drawSevenSegmentDigit(canvas, startX + i * slotW, startY, digitW, digitH, digits[i],
                              SEG_ON_FRAME);
    }
}

void drawLatencySweepBar(const Nv12Canvas& canvas, uint64_t frameIndex, uint32_t fps) noexcept {
    const uint32_t marginX = canvas.width / 16U;
    const uint32_t trackW = canvas.width - 2U * marginX;
    const uint32_t trackY = (canvas.height * 73U) / 100U;
    const uint32_t trackH = std::max(6U, canvas.height / 12U);
    fillRect(canvas, marginX, trackY, trackW, trackH, SWEEP_TRACK);

    const uint32_t cycleFrames = std::max(1U, fps);
    const auto phase = static_cast<uint32_t>(frameIndex % cycleFrames);
    const uint32_t cursorW = std::max(4U, trackW / std::min(cycleFrames, 32U));
    const uint32_t travelW = (trackW > cursorW) ? (trackW - cursorW) : 0U;
    const uint32_t cursorX =
        marginX + ((cycleFrames > 1U) ? ((phase * travelW) / (cycleFrames - 1U)) : 0U);
    fillRect(canvas, cursorX, trackY, cursorW, trackH, SWEEP_BAR);

    const uint32_t paritySize = std::max(4U, std::min(marginX / 2U, trackH));
    const YuvColor parityColor =
        bits::anySet(static_cast<uint32_t>(frameIndex), 1U) ? PARITY_ODD : PARITY_EVEN;
    fillRect(canvas, (marginX - paritySize) / 2U, trackY, paritySize, paritySize, parityColor);
}

uint32_t barcodeBandHeight(uint32_t height) noexcept { return std::max(6U, height / 12U); }

void drawBinaryFrameIdBarcode(const Nv12Canvas& canvas, uint32_t frameId) noexcept {
    const uint32_t bandH = barcodeBandHeight(canvas.height);
    const uint32_t bandY = canvas.height - bandH;
    for (uint32_t bit = 0U; bit < PATTERN_BARCODE_BITS; ++bit) {
        const uint32_t x0 = (bit * canvas.width) / PATTERN_BARCODE_BITS;
        const uint32_t x1 = ((bit + 1U) * canvas.width) / PATTERN_BARCODE_BITS;
        const bool isOne = bits::anySet(frameId, 1U << (PATTERN_BARCODE_BITS - 1U - bit));
        fillRect(canvas, x0, bandY, x1 - x0, bandH, isOne ? BARCODE_ONE : BARCODE_ZERO);
    }
}

} // namespace

bool renderPatternNv12(const PatternRenderParams& params, const Nv12Surface& dst) noexcept {
    const bool validDims = params.width >= PATTERN_MIN_WIDTH &&
                           params.height >= PATTERN_MIN_HEIGHT && (params.width % 2U) == 0U &&
                           (params.height % 2U) == 0U;
    const bool validDst = dst.yPlane != nullptr && dst.uvPlane != nullptr &&
                          dst.yStride >= params.width && dst.uvStride >= params.width;
    if (!validDims || !validDst) return false;

    const Nv12Canvas canvas{dst, params.width, params.height};
    fillRect(canvas, 0U, 0U, params.width, params.height, BG_COLOR);
    fillRect(canvas, 0U, 0U, params.width, 2U, BORDER_COLOR);
    fillRect(canvas, 0U, 0U, 2U, params.height, BORDER_COLOR);
    fillRect(canvas, params.width - 2U, 0U, 2U, params.height, BORDER_COLOR);

    drawColorCalibrationStrip(canvas);
    drawStopwatchDigits(canvas, params.elapsedMs);
    drawFrameIndexDigits(canvas, params.frameIndex);
    drawLatencySweepBar(canvas, params.frameIndex, params.fps);
    drawBinaryFrameIdBarcode(canvas, static_cast<uint32_t>(params.frameIndex));
    return true;
}

bool decodePatternBarcodeFromY(const uint8_t* yPlane, uint32_t width, uint32_t height,
                               size_t yStride, uint32_t& outFrameId) noexcept {
    if (yPlane == nullptr || width < PATTERN_MIN_WIDTH || height < PATTERN_MIN_HEIGHT ||
        yStride < width) {
        return false;
    }

    const uint32_t bandH = barcodeBandHeight(height);
    const uint32_t sampleY = height - (bandH / 2U) - 1U;
    const uint8_t* const row = yPlane + static_cast<size_t>(sampleY) * yStride;

    uint32_t decoded = 0U;
    for (uint32_t bit = 0U; bit < PATTERN_BARCODE_BITS; ++bit) {
        const uint32_t x0 = (bit * width) / PATTERN_BARCODE_BITS;
        const uint32_t x1 = ((bit + 1U) * width) / PATTERN_BARCODE_BITS;
        const uint32_t sampleX = (x0 + x1) / 2U;
        if (bits::u32(row[sampleX]) >= BARCODE_LUMA_THRESHOLD) {
            decoded |= 1U << (PATTERN_BARCODE_BITS - 1U - bit);
        }
    }
    outFrameId = decoded;
    return true;
}

bool decodePatternBarcodeFromRgb(const uint8_t* rgb, uint32_t width, uint32_t height,
                                 size_t strideBytes, uint32_t bytesPerPixel,
                                 uint32_t& outFrameId) noexcept {
    if (rgb == nullptr || width < PATTERN_MIN_WIDTH || height < PATTERN_MIN_HEIGHT ||
        (bytesPerPixel != 3U && bytesPerPixel != 4U) ||
        strideBytes < static_cast<size_t>(width) * bytesPerPixel) {
        return false;
    }

    const uint32_t bandH = barcodeBandHeight(height);
    const uint32_t sampleY = height - (bandH / 2U) - 1U;
    const uint8_t* const row = rgb + static_cast<size_t>(sampleY) * strideBytes;

    uint32_t decoded = 0U;
    for (uint32_t bit = 0U; bit < PATTERN_BARCODE_BITS; ++bit) {
        const uint32_t x0 = (bit * width) / PATTERN_BARCODE_BITS;
        const uint32_t x1 = ((bit + 1U) * width) / PATTERN_BARCODE_BITS;
        const uint32_t sampleX = (x0 + x1) / 2U;
        const size_t off = static_cast<size_t>(sampleX) * bytesPerPixel;
        const uint32_t luma =
            (bits::u32(row[off]) + bits::u32(row[off + 1U]) + bits::u32(row[off + 2U])) / 3U;
        if (luma >= 128U) decoded |= 1U << (PATTERN_BARCODE_BITS - 1U - bit);
    }
    outFrameId = decoded;
    return true;
}

} // namespace satellite::screen
