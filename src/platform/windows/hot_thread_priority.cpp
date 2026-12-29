// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/hot_thread_priority.h"

#include <winsock2.h>

#include <windows.h>

#include <avrt.h>

HotThreadPriority::HotThreadPriority(const wchar_t* mmcssTask) {
    // MMCSS keeps the thread scheduled under load without a priority that
    // competes with the system's own interrupt work.
    DWORD taskIndex = 0;
    handle_ =
        AvSetMmThreadCharacteristicsW(mmcssTask != nullptr ? mmcssTask : L"Games", &taskIndex);
    if (handle_ == nullptr) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); }
}

HotThreadPriority::~HotThreadPriority() {
    if (handle_ != nullptr) { AvRevertMmThreadCharacteristics(static_cast<HANDLE>(handle_)); }
}
