// SPDX-License-Identifier: LGPL-3.0-or-later

// Holds the display and system awake on Windows via PowerCreateRequest while a
// screen picture is shown. Thread-safe, idempotent and leak-free.
#pragma once

#include "core/ports.h"
#include "core/screen/keep_awake_port.h"

#include <winsock2.h>
#include <windows.h>

#include <mutex>

namespace satellite::screen {

class WinKeepAwakePort final : public IKeepAwakePort {
  public:
    explicit WinKeepAwakePort(ILogPort* log = nullptr) noexcept : log_(log) {}
    ~WinKeepAwakePort() override;
    WinKeepAwakePort(const WinKeepAwakePort&) = delete;
    WinKeepAwakePort& operator=(const WinKeepAwakePort&) = delete;

    void hold(bool awake) override;
    bool isHeld() const;

  private:
    void releaseRequests() noexcept;
    void logErrorOnce(const char* action, DWORD error);

    ILogPort* log_ = nullptr;
    mutable std::mutex mtx_;
    HANDLE requestHandle_ = nullptr;
    bool systemHeld_ = false;
    bool displayHeld_ = false;
    bool held_ = false;
    bool errorLogged_ = false;
};

} // namespace satellite::screen
