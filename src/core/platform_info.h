// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core host platform & architecture descriptors (zero OS headers).
// Single allowlisted site for host OS/arch detection across core, app, and net.
#pragma once

#include "core/screen/display_strategy_policy.h"

namespace satellite {

constexpr screen::HostPlatform currentHostPlatform() noexcept {
#if defined(_WIN32)
    return screen::HostPlatform::Windows;
#elif defined(__APPLE__)
    return screen::HostPlatform::MacOS;
#else
    return screen::HostPlatform::Linux;
#endif
}

constexpr const char* hostPlatformSlug() noexcept {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

constexpr const char* hostPlatformDisplayName() noexcept {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "Linux";
#endif
}

constexpr const char* hostArchSlug() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "unknown";
#endif
}

} // namespace satellite
