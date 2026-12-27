// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS picture pipeline: ScreenCaptureKit display capture (or pooled NV12
// barcode test pattern in -dev builds) feeding a VideoToolbox H.264/HEVC
// encoder with hardware-first selection and calm software fallback.
#pragma once

#include "core/screen/picture_port.h"
#include "platform/macos/screen/mac_display_topology.h"
#include "platform/macos/screen/mac_vdisplay.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace satellite::screen {

enum class MacPictureSource : uint8_t {
    Display,
    Pattern,
};

enum class MacEncoderMode : uint8_t {
    HardwarePreferred,
    SoftwareOnly,
};

struct MacEncoderProbe {
    bool hasH264Hardware = false;
    bool hasHevcHardware = false;
    bool hasHevcMain10Hardware = false;
    bool hasH264Software = false;
    bool hasHevcSoftware = false;
    bool usingSoftware = false;
    std::string encoderName;
};

// Queries VideoToolbox for available H.264 and HEVC encoders without starting
// capture or requesting permissions.
MacEncoderProbe probeMacVideoEncoders(MacEncoderMode mode = MacEncoderMode::HardwarePreferred);

// Checks macOS Screen Recording permission without prompting (wraps
// CGPreflightScreenCaptureAccess).
bool preflightMacScreenCaptureAccess() noexcept;

class MacPicturePort final : public IPicturePort {
  public:
    explicit MacPicturePort(MacPictureSource source = MacPictureSource::Display,
                            MacEncoderMode encoderMode = MacEncoderMode::HardwarePreferred,
                            std::shared_ptr<MacVirtualDisplayPort> vdisplay = nullptr,
                            std::shared_ptr<MacDisplayTopologyPort> topology = nullptr);
    ~MacPicturePort() override;
    MacPicturePort(const MacPicturePort&) = delete;
    MacPicturePort& operator=(const MacPicturePort&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override;

    // Pattern-mode seam for verifying Amendment K (still picture repeats).
    void setStill(bool still) noexcept;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace satellite::screen
