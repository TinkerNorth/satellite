// SPDX-License-Identifier: LGPL-3.0-or-later

// The CPU's fastest form of the parity kernel (core/screen/gf256.h defines what
// it computes and holds the portable form). Implementation lives in
// src/adapters/screen/gf_kernel.cpp.
#pragma once

#include "core/screen/gf256.h"

#include <span>

namespace satellite::screen {

struct GfKernel {
    const char* name;
    GfMultiplyAdd multiplyAdd;
};

// Every form this CPU can run, the portable one first and the fastest last.
// Needs a sodium_init() that already happened: libsodium reads the CPU features.
std::span<const GfKernel> availableGfKernels() noexcept;

// Chosen once, at start, and passed to whoever writes parity.
GfKernel fastestGfKernel() noexcept;

} // namespace satellite::screen
