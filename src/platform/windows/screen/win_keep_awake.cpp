// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_keep_awake.h"

#include <string>

namespace satellite::screen {

WinKeepAwakePort::~WinKeepAwakePort() {
    releaseRequests();
    if (requestHandle_ != nullptr) {
        CloseHandle(requestHandle_);
        requestHandle_ = nullptr;
    }
}

bool WinKeepAwakePort::isHeld() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return held_;
}

void WinKeepAwakePort::releaseRequests() noexcept {
    if (requestHandle_ != nullptr) {
        if (displayHeld_) {
            PowerClearRequest(requestHandle_, PowerRequestDisplayRequired);
            displayHeld_ = false;
        }
        if (systemHeld_) {
            PowerClearRequest(requestHandle_, PowerRequestSystemRequired);
            systemHeld_ = false;
        }
    }
    held_ = false;
}

void WinKeepAwakePort::logErrorOnce(const char* action, DWORD error) {
    if (errorLogged_ || log_ == nullptr) return;
    errorLogged_ = true;
    log_->logMsg(LogLevel::WARN, "screen",
                 std::string("Windows keep-awake ") + action + " failed (error " +
                     std::to_string(error) + ")");
}

void WinKeepAwakePort::hold(bool awake) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (awake == held_) return;

    if (awake) {
        if (requestHandle_ == nullptr) {
            REASON_CONTEXT context{};
            context.Version = POWER_REQUEST_CONTEXT_VERSION;
            context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
            wchar_t reason[] = L"Satellite is showing this PC's screen";
            context.Reason.SimpleReasonString = reason;
            HANDLE created = PowerCreateRequest(&context);
            if (created == nullptr || created == INVALID_HANDLE_VALUE) {
                logErrorOnce("PowerCreateRequest", GetLastError());
                return;
            }
            requestHandle_ = created;
        }
        // Microsoft Learn recommends requesting SystemRequired alongside DisplayRequired
        // so the PC does not sleep while the display is held awake.
        if (!systemHeld_) {
            if (PowerSetRequest(requestHandle_, PowerRequestSystemRequired) != 0) {
                systemHeld_ = true;
            } else {
                logErrorOnce("PowerSetRequest(SystemRequired)", GetLastError());
            }
        }
        if (!displayHeld_) {
            if (PowerSetRequest(requestHandle_, PowerRequestDisplayRequired) != 0) {
                displayHeld_ = true;
            } else {
                logErrorOnce("PowerSetRequest(DisplayRequired)", GetLastError());
            }
        }
        held_ = systemHeld_ || displayHeld_;
        return;
    }

    releaseRequests();
}

} // namespace satellite::screen
