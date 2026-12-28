// SPDX-License-Identifier: MIT
#pragma once

#include "core/lease_book.h"
#include "driver/wdf.h"

namespace satdisplay::driver {

NTSTATUS fillMonitorModes(const DisplaySpec& spec, UINT capacity, IDDCX_MONITOR_MODE* modes,
                          UINT& count, UINT& preferred);
NTSTATUS fillMonitorModes2(const DisplaySpec& spec, UINT capacity, IDDCX_MONITOR_MODE2* modes,
                           UINT& count, UINT& preferred);
NTSTATUS fillTargetModes(const DisplaySpec& spec, UINT capacity, IDDCX_TARGET_MODE* modes,
                         UINT& count);
NTSTATUS fillTargetModes2(const DisplaySpec& spec, UINT capacity, IDDCX_TARGET_MODE2* modes,
                          UINT& count);

} // namespace satdisplay::driver
