// SPDX-License-Identifier: LGPL-3.0-or-later

// Narrow internal capture-source testability seam for WinDisplayCaptureHub.
// Production concrete implementation (wrapping DxgiCapture + WgcCapture) lives
// strictly inside win_display_capture_hub.cpp so Law A3 preserves single-owner
// capture instantiation while enabling < 5 ms GPU-less unit tests of all DXGI
// recovery, WGC fallback, and multi-consumer cursor behaviors.
#pragma once

#ifdef _WIN32

#include "platform/windows/screen/dxgi_capture.h"
#include "platform/windows/screen/wgc_capture.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace satellite::screen::win {

class IWinCaptureSource {
  public:
    virtual ~IWinCaptureSource() = default;

    virtual void setWgcFrameArrivedEvent(HANDLE event) noexcept = 0;

    virtual bool initializeDxgi(std::string& errorDetail, int64_t& errorCode,
                                std::string_view targetDisplayId, bool failIfTargetNotFound) = 0;
    virtual bool initializeWgcFallback(std::string_view targetDisplayId, std::string& errorDetail,
                                       int64_t& errorCode) = 0;
    virtual bool switchToWgc(std::string& errorDetail, int64_t& errorCode) = 0;

    virtual bool usingWgc() const noexcept = 0;
    virtual DxgiAcquiredFrame acquireDxgi(uint32_t timeoutMs) = 0;
    virtual WgcAcquiredFrame acquireWgc() = 0;

    virtual bool reacquireDuplication(std::string& errorDetail, int64_t& errorCode) = 0;
    virtual bool recreateDevice(std::string& errorDetail, int64_t& errorCode) = 0;

    virtual ID3D11Device* device() const noexcept = 0;
    virtual ID3D11DeviceContext* context() const noexcept = 0;
    virtual const WinDisplaySnapshot& display() const noexcept = 0;

    virtual void shutdown() noexcept = 0;
};

} // namespace satellite::screen::win

#endif
