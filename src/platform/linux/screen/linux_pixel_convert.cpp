// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_pixel_convert.h"

#include "core/bits.h"
#include "core/byte_order.h"
#include "core/screen/win_color_math.h"

#include <algorithm>
#include <cstring>

#if defined(__x86_64__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#define LINUX_CSC_X86 1
#include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#define LINUX_CSC_NEON 1
#include <arm_neon.h>
#endif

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
// Fast integer-scaled DDA helper: computes source index without 64-bit division
// inside the inner pixel loop. Exact equivalence with (i * srcDim) / dstDim is
// preserved by accumulating `rem += srcDim; while (rem >= dstDim) { rem -= dstDim; ++s; }`.
// For 1:1 unscaled frames (`src == dst`), dedicated zero-division paths run directly.

inline uint8_t clampByteFast(int32_t v) noexcept {
    if (v <= 0) return 0U;
    if (v >= 255) return 255U;
    return static_cast<uint8_t>(v);
}

inline uint8_t bt709Y(int32_t r, int32_t g, int32_t b) noexcept {
    const auto sum = static_cast<uint32_t>(47 * r + 157 * g + 16 * b + 128);
    return clampByteFast(16 + static_cast<int32_t>(sum >> 8U));
}

inline uint8_t bt709U(int32_t r, int32_t g, int32_t b) noexcept {
    // Adding 32768 (= 128 * 256) keeps the shifted value positive for RGB in [0, 255]
    // while preserving exact floor-division rounding.
    const auto shifted = static_cast<uint32_t>(32768 + (-26 * r - 87 * g + 112 * b + 128));
    return clampByteFast(static_cast<int32_t>(shifted >> 8U));
}

inline uint8_t bt709V(int32_t r, int32_t g, int32_t b) noexcept {
    const auto shifted = static_cast<uint32_t>(32768 + (112 * r - 102 * g - 10 * b + 128));
    return clampByteFast(static_cast<int32_t>(shifted >> 8U));
}

inline uint8_t bt709Y(Rgb8 c) noexcept { return bt709Y(c.r, c.g, c.b); }
inline uint8_t bt709U(Rgb8 c) noexcept { return bt709U(c.r, c.g, c.b); }
inline uint8_t bt709V(Rgb8 c) noexcept { return bt709V(c.r, c.g, c.b); }

#if defined(LINUX_CSC_X86) && (defined(__GNUC__) || defined(__clang__))
template <bool IsBgrx>
__attribute__((target("ssse3")))
uint32_t convertRgbx1to1ToNv12RowPairSsse3(const uint8_t* row0, const uint8_t* row1, uint8_t* yRow0,
                                           uint8_t* yRow1, uint8_t* uvRow,
                                           uint32_t width) noexcept {
    constexpr char R_OFF = IsBgrx ? 2 : 0;
    constexpr char G_OFF = 1;
    constexpr char B_OFF = IsBgrx ? 0 : 2;
    const __m128i shufRLo = _mm_setr_epi8(R_OFF, -1, R_OFF + 4, -1, R_OFF + 8, -1, R_OFF + 12, -1,
                                          -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i shufRHi = _mm_setr_epi8(-1, -1, -1, -1, -1, -1, -1, -1, R_OFF, -1, R_OFF + 4, -1,
                                          R_OFF + 8, -1, R_OFF + 12, -1);
    const __m128i shufGLo = _mm_setr_epi8(G_OFF, -1, G_OFF + 4, -1, G_OFF + 8, -1, G_OFF + 12, -1,
                                          -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i shufGHi = _mm_setr_epi8(-1, -1, -1, -1, -1, -1, -1, -1, G_OFF, -1, G_OFF + 4, -1,
                                          G_OFF + 8, -1, G_OFF + 12, -1);
    const __m128i shufBLo = _mm_setr_epi8(B_OFF, -1, B_OFF + 4, -1, B_OFF + 8, -1, B_OFF + 12, -1,
                                          -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i shufBHi = _mm_setr_epi8(-1, -1, -1, -1, -1, -1, -1, -1, B_OFF, -1, B_OFF + 4, -1,
                                          B_OFF + 8, -1, B_OFF + 12, -1);

    const __m128i cYr = _mm_set1_epi16(47);
    const __m128i cYg = _mm_set1_epi16(157);
    const __m128i cYb = _mm_set1_epi16(16);
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i c16 = _mm_set1_epi16(16);
    const __m128i c2 = _mm_set1_epi16(2);
    const __m128i cBiasUv = _mm_set1_epi16(-32640); // 32768 + 128 mod 65536
    const __m128i cUr = _mm_set1_epi16(-26);
    const __m128i cUg = _mm_set1_epi16(-87);
    const __m128i cUb = _mm_set1_epi16(112);
    const __m128i cVr = _mm_set1_epi16(112);
    const __m128i cVg = _mm_set1_epi16(-102);
    const __m128i cVb = _mm_set1_epi16(-10);

    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
        const auto* src0 = reinterpret_cast<const __m128i*>(row0 + size_t{x} * 4U);
        const auto* src1 = reinterpret_cast<const __m128i*>(row1 + size_t{x} * 4U);
        const __m128i a0 = _mm_loadu_si128(src0);
        const __m128i b0 = _mm_loadu_si128(src0 + 1);
        const __m128i a1 = _mm_loadu_si128(src1);
        const __m128i b1 = _mm_loadu_si128(src1 + 1);

        const __m128i r0 =
            _mm_or_si128(_mm_shuffle_epi8(a0, shufRLo), _mm_shuffle_epi8(b0, shufRHi));
        const __m128i g0 =
            _mm_or_si128(_mm_shuffle_epi8(a0, shufGLo), _mm_shuffle_epi8(b0, shufGHi));
        const __m128i b0v =
            _mm_or_si128(_mm_shuffle_epi8(a0, shufBLo), _mm_shuffle_epi8(b0, shufBHi));
        const __m128i r1 =
            _mm_or_si128(_mm_shuffle_epi8(a1, shufRLo), _mm_shuffle_epi8(b1, shufRHi));
        const __m128i g1 =
            _mm_or_si128(_mm_shuffle_epi8(a1, shufGLo), _mm_shuffle_epi8(b1, shufGHi));
        const __m128i b1v =
            _mm_or_si128(_mm_shuffle_epi8(a1, shufBLo), _mm_shuffle_epi8(b1, shufBHi));

        // Unsigned 16-bit sum in [128..56228] -> logical >> 8 + 16 gives exact BT.709 Y.
        const __m128i y0Sum =
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(r0, cYr), _mm_mullo_epi16(g0, cYg)),
                          _mm_add_epi16(_mm_mullo_epi16(b0v, cYb), c128));
        const __m128i y1Sum =
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(r1, cYr), _mm_mullo_epi16(g1, cYg)),
                          _mm_add_epi16(_mm_mullo_epi16(b1v, cYb), c128));
        const __m128i y0 = _mm_add_epi16(_mm_srli_epi16(y0Sum, 8), c16);
        const __m128i y1 = _mm_add_epi16(_mm_srli_epi16(y1Sum, 8), c16);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(yRow0 + x), _mm_packus_epi16(y0, y0));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(yRow1 + x), _mm_packus_epi16(y1, y1));

        // 2x2 chroma box filter for 4 UV pairs.
        const __m128i rPair = _mm_hadd_epi16(_mm_add_epi16(r0, r1), _mm_setzero_si128());
        const __m128i gPair = _mm_hadd_epi16(_mm_add_epi16(g0, g1), _mm_setzero_si128());
        const __m128i bPair = _mm_hadd_epi16(_mm_add_epi16(b0v, b1v), _mm_setzero_si128());
        const __m128i rAvg = _mm_srli_epi16(_mm_add_epi16(rPair, c2), 2);
        const __m128i gAvg = _mm_srli_epi16(_mm_add_epi16(gPair, c2), 2);
        const __m128i bAvg = _mm_srli_epi16(_mm_add_epi16(bPair, c2), 2);

        const __m128i uSum = _mm_add_epi16(
            cBiasUv,
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(rAvg, cUr), _mm_mullo_epi16(gAvg, cUg)),
                          _mm_mullo_epi16(bAvg, cUb)));
        const __m128i vSum = _mm_add_epi16(
            cBiasUv,
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(rAvg, cVr), _mm_mullo_epi16(gAvg, cVg)),
                          _mm_mullo_epi16(bAvg, cVb)));
        const __m128i u8 = _mm_packus_epi16(_mm_srli_epi16(uSum, 8), _mm_setzero_si128());
        const __m128i v8 = _mm_packus_epi16(_mm_srli_epi16(vSum, 8), _mm_setzero_si128());
        _mm_storel_epi64(reinterpret_cast<__m128i*>(uvRow + x), _mm_unpacklo_epi8(u8, v8));
    }
    return x;
}
#endif

template <bool IsBgrx>
void convertRgbx1to1ToNv12RowPair(const uint8_t* row0, const uint8_t* row1, uint8_t* yRow0,
                                  uint8_t* yRow1, uint8_t* uvRow, uint32_t width) noexcept {
    uint32_t x = 0U;
#if defined(LINUX_CSC_X86) && (defined(__GNUC__) || defined(__clang__))
    static const bool hasSsse3 = (__builtin_cpu_supports("ssse3") != 0);
    if (hasSsse3) {
        x = convertRgbx1to1ToNv12RowPairSsse3<IsBgrx>(row0, row1, yRow0, yRow1, uvRow, width);
    }
#elif defined(LINUX_CSC_NEON)
    const int16x8_t cYr = vdupq_n_s16(47);
    const int16x8_t cYg = vdupq_n_s16(157);
    const int16x8_t cYb = vdupq_n_s16(16);
    const int16x8_t c128 = vdupq_n_s16(128);
    const uint8x8_t c16u = vdup_n_u8(16);
    for (; x + 8U <= width; x += 8U) {
        const uint8x8x4_t p0 = vld4_u8(row0 + size_t{x} * 4U);
        const uint8x8x4_t p1 = vld4_u8(row1 + size_t{x} * 4U);
        const uint8x8_t r0u = IsBgrx ? p0.val[2] : p0.val[0];
        const uint8x8_t g0u = p0.val[1];
        const uint8x8_t b0u = IsBgrx ? p0.val[0] : p0.val[2];
        const uint8x8_t r1u = IsBgrx ? p1.val[2] : p1.val[0];
        const uint8x8_t g1u = p1.val[1];
        const uint8x8_t b1u = IsBgrx ? p1.val[0] : p1.val[2];

        const int16x8_t r0 = vreinterpretq_s16_u16(vmovl_u8(r0u));
        const int16x8_t g0 = vreinterpretq_s16_u16(vmovl_u8(g0u));
        const int16x8_t b0 = vreinterpretq_s16_u16(vmovl_u8(b0u));
        const int16x8_t r1 = vreinterpretq_s16_u16(vmovl_u8(r1u));
        const int16x8_t g1 = vreinterpretq_s16_u16(vmovl_u8(g1u));
        const int16x8_t b1 = vreinterpretq_s16_u16(vmovl_u8(b1u));

        int16x8_t y0 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128, r0, cYr), g0, cYg), b0, cYb);
        int16x8_t y1 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128, r1, cYr), g1, cYg), b1, cYb);
        vst1_u8(yRow0 + x, vqadd_u8(vqshrun_n_s16(y0, 8), c16u));
        vst1_u8(yRow1 + x, vqadd_u8(vqshrun_n_s16(y1, 8), c16u));

        // Pairwise 2x2 average for 4 chroma samples.
        const uint16x4_t rSum = vpaddl_u8(r0u);
        const uint16x4_t rSum1 = vpaddl_u8(r1u);
        const uint16x4_t gSum = vpaddl_u8(g0u);
        const uint16x4_t gSum1 = vpaddl_u8(g1u);
        const uint16x4_t bSum = vpaddl_u8(b0u);
        const uint16x4_t bSum1 = vpaddl_u8(b1u);
        const uint16x4_t rAvg = vrshr_n_u16(vadd_u16(rSum, rSum1), 2);
        const uint16x4_t gAvg = vrshr_n_u16(vadd_u16(gSum, gSum1), 2);
        const uint16x4_t bAvg = vrshr_n_u16(vadd_u16(bSum, bSum1), 2);

        uint16_t rArr[4]{};
        uint16_t gArr[4]{};
        uint16_t bArr[4]{};
        vst1_u16(rArr, rAvg);
        vst1_u16(gArr, gAvg);
        vst1_u16(bArr, bAvg);
        for (uint32_t k = 0U; k < 4U; ++k) {
            uvRow[x + k * 2U] = bt709U(rArr[k], gArr[k], bArr[k]);
            uvRow[x + k * 2U + 1U] = bt709V(rArr[k], gArr[k], bArr[k]);
        }
    }
#endif
    for (; x < width; x += 2U) {
        const uint8_t* const p00 = row0 + size_t{x} * 4U;
        const uint8_t* const p01 = p00 + 4U;
        const uint8_t* const p10 = row1 + size_t{x} * 4U;
        const uint8_t* const p11 = p10 + 4U;
        const int32_t r00 = IsBgrx ? p00[2] : p00[0];
        const int32_t g00 = p00[1];
        const int32_t b00 = IsBgrx ? p00[0] : p00[2];
        const int32_t r01 = IsBgrx ? p01[2] : p01[0];
        const int32_t g01 = p01[1];
        const int32_t b01 = IsBgrx ? p01[0] : p01[2];
        const int32_t r10 = IsBgrx ? p10[2] : p10[0];
        const int32_t g10 = p10[1];
        const int32_t b10 = IsBgrx ? p10[0] : p10[2];
        const int32_t r11 = IsBgrx ? p11[2] : p11[0];
        const int32_t g11 = p11[1];
        const int32_t b11 = IsBgrx ? p11[0] : p11[2];

        yRow0[x] = bt709Y(r00, g00, b00);
        yRow0[x + 1U] = bt709Y(r01, g01, b01);
        yRow1[x] = bt709Y(r10, g10, b10);
        yRow1[x + 1U] = bt709Y(r11, g11, b11);
        const int32_t rAvg = (r00 + r01 + r10 + r11 + 2) / 4;
        const int32_t gAvg = (g00 + g01 + g10 + g11 + 2) / 4;
        const int32_t bAvg = (b00 + b01 + b10 + b11 + 2) / 4;
        uvRow[x] = bt709U(rAvg, gAvg, bAvg);
        uvRow[x + 1U] = bt709V(rAvg, gAvg, bAvg);
    }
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

    // Fast 1:1 unscaled path (zero per-pixel divisions, SIMD-accelerated for BGRx/RGBx).
    if (src.width == dst.width && src.height == dst.height) {
        const bool isBgrx = (src.drmFormat == FOURCC_XRGB8888 || src.drmFormat == FOURCC_ARGB8888);
        const bool isRgbx = (src.drmFormat == FOURCC_XBGR8888 || src.drmFormat == FOURCC_ABGR8888);
        for (uint32_t dy = 0; dy < dst.height; dy += 2U) {
            const uint8_t* const row0 = src.data + size_t{dy} * src.stride;
            const uint8_t* const row1 = src.data + size_t{dy + 1U} * src.stride;
            uint8_t* const yRow0 = dst.yPlane + size_t{dy} * dst.yStride;
            uint8_t* const yRow1 = dst.yPlane + size_t{dy + 1U} * dst.yStride;
            uint8_t* const uvRow = dst.uvPlane + size_t{dy / 2U} * dst.uvStride;
            if (isBgrx) {
                convertRgbx1to1ToNv12RowPair<true>(row0, row1, yRow0, yRow1, uvRow, dst.width);
            } else if (isRgbx) {
                convertRgbx1to1ToNv12RowPair<false>(row0, row1, yRow0, yRow1, uvRow, dst.width);
            } else {
                for (uint32_t dx = 0; dx < dst.width; dx += 2U) {
                    const Rgb8 c00 = readRgbPixel(row0 + size_t{dx} * 4U, src.drmFormat);
                    const Rgb8 c01 = readRgbPixel(row0 + size_t{dx + 1U} * 4U, src.drmFormat);
                    const Rgb8 c10 = readRgbPixel(row1 + size_t{dx} * 4U, src.drmFormat);
                    const Rgb8 c11 = readRgbPixel(row1 + size_t{dx + 1U} * 4U, src.drmFormat);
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
        }
        return true;
    }

    // Scaled path: incremental DDA stepping eliminates 64-bit divisions per pixel.
    const uint32_t stepXWhole = src.width / dst.width;
    const uint32_t stepXRem = src.width % dst.width;
    const uint32_t stepYWhole = src.height / dst.height;
    const uint32_t stepYRem = src.height % dst.height;
    uint32_t sy = 0U;
    uint32_t syErr = 0U;
    const auto advanceY = [&]() noexcept {
        sy += stepYWhole;
        syErr += stepYRem;
        if (syErr >= dst.height) {
            syErr -= dst.height;
            ++sy;
        }
    };

    for (uint32_t dy = 0; dy < dst.height; dy += 2U) {
        const uint32_t sy0 = sy;
        advanceY();
        const uint32_t sy1 = sy;
        advanceY();
        const uint8_t* const row0 = src.data + size_t{sy0} * src.stride;
        const uint8_t* const row1 = src.data + size_t{sy1} * src.stride;
        uint8_t* const yRow0 = dst.yPlane + size_t{dy} * dst.yStride;
        uint8_t* const yRow1 = dst.yPlane + size_t{dy + 1U} * dst.yStride;
        uint8_t* const uvRow = dst.uvPlane + size_t{dy / 2U} * dst.uvStride;

        uint32_t sx = 0U;
        uint32_t sxErr = 0U;
        const auto advanceX = [&]() noexcept {
            sx += stepXWhole;
            sxErr += stepXRem;
            if (sxErr >= dst.width) {
                sxErr -= dst.width;
                ++sx;
            }
        };
        for (uint32_t dx = 0; dx < dst.width; dx += 2U) {
            const uint32_t sx0 = sx;
            advanceX();
            const uint32_t sx1 = sx;
            advanceX();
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
