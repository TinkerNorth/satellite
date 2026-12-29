// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows capture/encode pipeline thread environment helpers:
//   - ScopedPipelineApartment: single-thread MTA COM / WinRT RoInitialize + RoUninitialize
//     (ERR-R4-01: always instantiated & destroyed strictly on the owning worker thread).
//   - ScopedMmcssGames: raises steady-state GPU capture/encode threads to MMCSS "Games"
//     priority (falling back to THREAD_PRIORITY_HIGHEST) with zero tracked locks.
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <roapi.h>

namespace satellite::screen::win {

class ScopedPipelineApartment {
  public:
    ScopedPipelineApartment() noexcept {
        pinWindowsComMta();
        const HRESULT roHr = RoInitialize(RO_INIT_MULTITHREADED);
        if (SUCCEEDED(roHr)) {
            roOwned_ = true;
            return;
        }
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comOwned_ = SUCCEEDED(comHr);
    }

    ~ScopedPipelineApartment() {
        if (roOwned_) {
            RoUninitialize();
        } else if (comOwned_) {
            CoUninitialize();
        }
    }

    ScopedPipelineApartment(const ScopedPipelineApartment&) = delete;
    ScopedPipelineApartment& operator=(const ScopedPipelineApartment&) = delete;

  private:
    bool roOwned_ = false;
    bool comOwned_ = false;
};

class ScopedMmcssGames {
  public:
    ScopedMmcssGames() {
        using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        avrtMod_ = loadSystem32Dll(L"avrt.dll");
        if (avrtMod_) {
            auto* setFn = procAddress<AvSetMmThreadCharacteristicsWFn>(
                avrtMod_.get(), "AvSetMmThreadCharacteristicsW");
            revertFn_ = procAddress<AvRevertMmThreadCharacteristicsFn>(
                avrtMod_.get(), "AvRevertMmThreadCharacteristics");
            if (setFn != nullptr) {
                DWORD taskIdx = 0;
                taskHandle_ = setFn(L"Games", &taskIdx);
            }
        }
        if (taskHandle_ == nullptr) {
            const BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            if (ok == FALSE) {
                // Keep normal thread priority if OS rejects elevation.
            }
        }
    }

    ~ScopedMmcssGames() {
        if (taskHandle_ != nullptr && revertFn_ != nullptr) {
            const BOOL ok = revertFn_(taskHandle_);
            if (ok == FALSE) { taskHandle_ = nullptr; }
        }
    }

    ScopedMmcssGames(const ScopedMmcssGames&) = delete;
    ScopedMmcssGames& operator=(const ScopedMmcssGames&) = delete;

  private:
    using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);
    UniqueModule avrtMod_;
    AvRevertMmThreadCharacteristicsFn revertFn_ = nullptr;
    HANDLE taskHandle_ = nullptr;
};

} // namespace satellite::screen::win

#endif
