// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows multi-monitor enumeration (QueryDisplayConfig + IDXGIOutput6) with
// privacy-safe client labels ("Display 1", "Display 2"), owner-only friendly
// names, stable opaque display IDs ("disp:<8-hex>"), HDR10 detection, and
// virtual display tagging. Pure helpers compile and run on every OS in CI.
#pragma once

#include "core/screen/display_strategy_policy.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace satellite::screen::win {

// Computes a deterministic, privacy-safe opaque display ID ("disp:<8-hex>")
// from adapter LUID + target ID / GDI name without exposing monitor serials.
std::string computeStableDisplayId(uint32_t luidLow, int32_t luidHigh, uint32_t targetId,
                                   std::string_view gdiDeviceName);

// Formats the privacy-safe label exposed on unauthenticated /api/server/capabilities
// ("Display 1", "Display 2", ...).
std::string formatPrivacySafeDisplayLabel(size_t oneBasedIndex);

// Classifies whether a display adapter or monitor name belongs to a known virtual
// display driver (SatelliteVDisplay, SudoVDA, MttVDD, or Parsec VDD).
VirtualDisplayDriverId classifyVirtualDisplayText(std::string_view adapterOrMonitorName) noexcept;

#ifdef _WIN32

struct EnumeratedWinDisplay {
    DisplayDescriptor descriptor;
    std::wstring gdiDeviceName;
    HMONITOR monitor = nullptr;
    uint32_t adapterLuidLow = 0U;
    int32_t adapterLuidHigh = 0;
    uint32_t targetId = 0U;
    uint32_t sourceId = 0U;
    int32_t posX = 0;
    int32_t posY = 0;
    float maxLuminanceNits = 0.0f;
    VirtualDisplayDriverId virtualDriverId = VirtualDisplayDriverId::None;
};

// Enumerates all active displays (physical + virtual) via QueryDisplayConfig
// enriched with DXGI output HDR10 metadata.
std::vector<EnumeratedWinDisplay> enumerateWindowsDisplays();

// Returns just the pure DisplayDescriptor list for ScreenOverview / capabilities.
std::vector<DisplayDescriptor> listWindowsDisplayDescriptors();

#endif

} // namespace satellite::screen::win
