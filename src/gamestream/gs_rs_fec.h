// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room systematic Vandermonde Reed-Solomon parity matrix builder over
// GF(2^8) with primitive polynomial 0x11D (x^8 + x^4 + x^3 + x^2 + 1) and
// primitive element alpha = 2, matching the GameStream / Moonlight FEC wire
// convention for both video (variable k, m with k + m <= 255) and audio RS(6,4).
//
// Mathematical construction:
//   Let V be the (k + m) x k Vandermonde evaluation matrix at points:
//     x_0 = 0,  x_r = alpha^(r - 1) for r = 1 .. k + m - 1.
//   The systematic generator matrix is G = V * V_top^{-1} = [ I_k ; P ],
//   where P = V_bottom * V_top^{-1} has entry P[p][s] = L_s(y_p), the s-th
//   Lagrange basis polynomial for {x_0, ..., x_{k-1}} evaluated at
//   y_p = x_{k + p} = alpha^(k - 1 + p).
//   Using the barycentric Lagrange form computes P in O(k^2 + m*k) GF ops
//   with zero heap allocations and zero k x k temporary matrices.
#pragma once

#include "core/screen/gf256.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace satellite::gamestream {

// Evaluation abscissa x_idx for row idx of the systematic Vandermonde matrix:
// row 0 evaluates at 0, row r >= 1 evaluates at alpha^(r - 1) = exp[r - 1].
constexpr uint8_t rsEvalPoint(size_t row) noexcept {
    if (row == 0U) { return 0U; }
    return screen::GF_LOG_TABLES.exp[(row - 1U) % screen::GF_ORDER];
}

// Computes the m x k systematic Vandermonde parity matrix P into `parityOut`
// (row-major: row p, col s at parityOut[p * k + s]). Requires k >= 1, m >= 1,
// and k + m <= 255. Zero heap allocations; O(k^2 + m*k) field operations.
constexpr bool buildVandermondeParityMatrix(size_t k, size_t m, uint8_t* parityOut) noexcept {
    if (k == 0U || m == 0U || k + m > screen::GF_ORDER || parityOut == nullptr) { return false; }

    std::array<uint8_t, screen::GF_ORDER> x{};
    for (size_t j = 0U; j < k; ++j) { x[j] = rsEvalPoint(j); }

    // Denominators w[s] = prod_{j != s} (x_s ^ x_j).
    std::array<uint8_t, screen::GF_ORDER> w{};
    for (size_t s = 0U; s < k; ++s) {
        uint8_t prod = 1U;
        for (size_t j = 0U; j < k; ++j) {
            if (j == s) { continue; }
            prod = screen::gfMultiply(prod, static_cast<uint8_t>(x[s] ^ x[j]));
        }
        w[s] = prod;
    }

    for (size_t p = 0U; p < m; ++p) {
        const uint8_t yp = rsEvalPoint(k + p);
        uint8_t wp = 1U;
        for (size_t j = 0U; j < k; ++j) {
            wp = screen::gfMultiply(wp, static_cast<uint8_t>(yp ^ x[j]));
        }
        for (size_t s = 0U; s < k; ++s) {
            const uint8_t denom = screen::gfMultiply(w[s], static_cast<uint8_t>(yp ^ x[s]));
            parityOut[(p * k) + s] = screen::gfMultiply(wp, screen::gfInverse(denom));
        }
    }
    return true;
}

template <size_t K, size_t M>
constexpr std::array<std::array<uint8_t, K>, M> makeFixedVandermondeParity() noexcept {
    std::array<uint8_t, M * K> flat{};
    buildVandermondeParityMatrix(K, M, flat.data());
    std::array<std::array<uint8_t, K>, M> mat{};
    for (size_t p = 0U; p < M; ++p) {
        for (size_t s = 0U; s < K; ++s) { mat[p][s] = flat[(p * K) + s]; }
    }
    return mat;
}

// Compile-time systematic Vandermonde RS(6,4) parity matrix for 5 ms Opus audio FEC.
inline constexpr std::array<std::array<uint8_t, 4>, 2> AUDIO_RS_6_4_PARITY =
    makeFixedVandermondeParity<4U, 2U>();

// Compile-time algebraic self-check: P * V_top == V_bottom for RS(6,4).
static_assert(
    []() constexpr {
        for (size_t p = 0U; p < 2U; ++p) {
            const uint8_t yp = rsEvalPoint(4U + p);
            uint8_t ypPow = 1U;
            for (size_t c = 0U; c < 4U; ++c) {
                uint8_t lhs = 0U;
                for (size_t s = 0U; s < 4U; ++s) {
                    const uint8_t xs = rsEvalPoint(s);
                    uint8_t xsPow = 1U;
                    if (c > 0U) {
                        xsPow = (xs == 0U) ? uint8_t{0U} : uint8_t{1U};
                        for (size_t e = 0U; e < c; ++e) { xsPow = screen::gfMultiply(xsPow, xs); }
                    }
                    lhs ^= screen::gfMultiply(AUDIO_RS_6_4_PARITY[p][s], xsPow);
                }
                if (lhs != ypPow) { return false; }
                ypPow = screen::gfMultiply(ypPow, yp);
            }
        }
        return true;
    }(),
    "AUDIO_RS_6_4_PARITY must satisfy P * V_top == V_bottom over GF(2^8) 0x11D");

} // namespace satellite::gamestream
