// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/gf_kernel.h"

#include <sodium.h>

#include <array>
#include <cstddef>

#if defined(__x86_64__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#define GF_KERNEL_X86 1
#include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#define GF_KERNEL_NEON 1
#include <arm_neon.h>
#endif

// GCC and Clang compile an instruction set beyond the baseline only in a
// function that names it; MSVC takes the intrinsics anywhere.
#if defined(__GNUC__) || defined(__clang__)
#define GF_KERNEL_TARGET(features) __attribute__((target(features)))
#else
#define GF_KERNEL_TARGET(features)
#endif

namespace satellite::screen {

namespace {

#if defined(GF_KERNEL_X86)

GF_KERNEL_TARGET("ssse3")
void multiplyAddSsse3(uint8_t* out, const uint8_t* in, size_t bytes, uint8_t coefficient) noexcept {
    if (coefficient == 0U) return;
    constexpr size_t STEP = sizeof(__m128i);
    size_t i = 0;
    if (coefficient == 1U) {
        for (; i + STEP <= bytes; i += STEP) {
            const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
            const __m128i sum = _mm_loadu_si128(reinterpret_cast<const __m128i*>(out + i));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_xor_si128(sum, x));
        }
        gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
        return;
    }
    const GfNibbleTable& table = GF_NIBBLE_TABLES[coefficient];
    const __m128i low = _mm_loadu_si128(reinterpret_cast<const __m128i*>(table.low.data()));
    const __m128i high = _mm_loadu_si128(reinterpret_cast<const __m128i*>(table.high.data()));
    const __m128i nibble = _mm_set1_epi8(0x0F);
    for (; i + STEP <= bytes; i += STEP) {
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
        const __m128i sum = _mm_loadu_si128(reinterpret_cast<const __m128i*>(out + i));
        const __m128i lowPart = _mm_shuffle_epi8(low, _mm_and_si128(x, nibble));
        const __m128i highPart =
            _mm_shuffle_epi8(high, _mm_and_si128(_mm_srli_epi16(x, 4), nibble));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                         _mm_xor_si128(sum, _mm_xor_si128(lowPart, highPart)));
    }
    gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
}

GF_KERNEL_TARGET("avx2")
void multiplyAddAvx2(uint8_t* out, const uint8_t* in, size_t bytes, uint8_t coefficient) noexcept {
    if (coefficient == 0U) return;
    static_assert(sizeof(GfNibbleTable) == sizeof(__m256i) && offsetof(GfNibbleTable, low) == 0 &&
                  offsetof(GfNibbleTable, high) == GF_NIBBLES);
    constexpr size_t STEP = sizeof(__m256i);
    constexpr size_t STEP16 = sizeof(__m128i);
    size_t i = 0;
    if (coefficient == 1U) {
        for (; i + STEP <= bytes; i += STEP) {
            const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i));
            const __m256i sum = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(out + i));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), _mm256_xor_si256(sum, x));
        }
        if (i + STEP16 <= bytes) {
            const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
            const __m128i sum = _mm_loadu_si128(reinterpret_cast<const __m128i*>(out + i));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_xor_si128(sum, x));
            i += STEP16;
        }
        _mm256_zeroupper();
        if (i < bytes) gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
        return;
    }
    constexpr int BROADCAST_LOW_LANE = 0x00;
    constexpr int BROADCAST_HIGH_LANE = 0x11;
    const GfNibbleTable& table = GF_NIBBLE_TABLES[coefficient];
    // Load both 16-byte tables in a single VEX-256 load and handle any 16-byte tail with
    // VEX-128 instructions before a single vzeroupper, avoiding mid-block AVX/SSE transitions.
    const __m256i both = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&table));
    const __m256i low = _mm256_permute2x128_si256(both, both, BROADCAST_LOW_LANE);
    const __m256i high = _mm256_permute2x128_si256(both, both, BROADCAST_HIGH_LANE);
    const __m256i nibble = _mm256_set1_epi8(0x0F);
    for (; i + STEP <= bytes; i += STEP) {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i));
        const __m256i sum = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(out + i));
        const __m256i lowPart = _mm256_shuffle_epi8(low, _mm256_and_si256(x, nibble));
        const __m256i highPart =
            _mm256_shuffle_epi8(high, _mm256_and_si256(_mm256_srli_epi16(x, 4), nibble));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i),
                            _mm256_xor_si256(sum, _mm256_xor_si256(lowPart, highPart)));
    }
    if (i + STEP16 <= bytes) {
        const __m128i low128 = _mm256_castsi256_si128(low);
        const __m128i high128 = _mm256_castsi256_si128(high);
        const __m128i nibble128 = _mm256_castsi256_si128(nibble);
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
        const __m128i sum = _mm_loadu_si128(reinterpret_cast<const __m128i*>(out + i));
        const __m128i lowPart = _mm_shuffle_epi8(low128, _mm_and_si128(x, nibble128));
        const __m128i highPart =
            _mm_shuffle_epi8(high128, _mm_and_si128(_mm_srli_epi16(x, 4), nibble128));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                         _mm_xor_si128(sum, _mm_xor_si128(lowPart, highPart)));
        i += STEP16;
    }
    _mm256_zeroupper();
    if (i < bytes) gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
}

#elif defined(GF_KERNEL_NEON)

void multiplyAddNeon(uint8_t* out, const uint8_t* in, size_t bytes, uint8_t coefficient) noexcept {
    if (coefficient == 0U) return;
    constexpr size_t STEP = sizeof(uint8x16_t);
    size_t i = 0;
    if (coefficient == 1U) {
        for (; i + STEP <= bytes; i += STEP) {
            vst1q_u8(out + i, veorq_u8(vld1q_u8(out + i), vld1q_u8(in + i)));
        }
        gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
        return;
    }
    const GfNibbleTable& table = GF_NIBBLE_TABLES[coefficient];
    const uint8x16_t low = vld1q_u8(table.low.data());
    const uint8x16_t high = vld1q_u8(table.high.data());
    const uint8x16_t nibble = vdupq_n_u8(0x0F);
    for (; i + STEP <= bytes; i += STEP) {
        const uint8x16_t x = vld1q_u8(in + i);
        const uint8x16_t product =
            veorq_u8(vqtbl1q_u8(low, vandq_u8(x, nibble)), vqtbl1q_u8(high, vshrq_n_u8(x, 4)));
        vst1q_u8(out + i, veorq_u8(vld1q_u8(out + i), product));
    }
    gfMultiplyAddScalar(out + i, in + i, bytes - i, coefficient);
}

#endif

struct KernelList {
    std::array<GfKernel, 3> kernels{{{"scalar", gfMultiplyAddScalar}}};
    size_t count = 1;

    void add(const char* name, GfMultiplyAdd multiplyAdd) noexcept {
        kernels[count++] = {name, multiplyAdd};
    }
};

KernelList detectKernels() noexcept {
    KernelList list;
#if defined(GF_KERNEL_X86)
    if (sodium_runtime_has_ssse3() != 0) list.add("ssse3", multiplyAddSsse3);
    if (sodium_runtime_has_avx2() != 0) list.add("avx2", multiplyAddAvx2);
#elif defined(GF_KERNEL_NEON)
    list.add("neon", multiplyAddNeon); // part of the arm64 baseline
#endif
    return list;
}

} // namespace

std::span<const GfKernel> availableGfKernels() noexcept {
    static const KernelList list = detectKernels();
    return std::span(list.kernels).first(list.count);
}

GfKernel fastestGfKernel() noexcept { return availableGfKernels().back(); }

} // namespace satellite::screen
