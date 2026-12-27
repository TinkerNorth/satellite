// SPDX-License-Identifier: LGPL-3.0-or-later

// X11 screen capture via runtime-loaded libX11, libXext (MIT-SHM), libXdamage,
// libXfixes (cursor compositing), and libXrandr (monitor geometry & mode change
// events). Works seamlessly on non-portal X11 desktop environments and WMs
// without needing xdg-desktop-portal consent.
#pragma once

#include "platform/linux/screen/linux_capture.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace satellite::screen::linuxos {

// Initializes Xlib thread safety once via runtime-loaded libX11.so.6 (zero
// link-time libX11 dependency). Call before opening any X11 / GTK3 display.
void ensureX11ThreadsInitialized() noexcept;

class X11Capture final : public ILinuxCapture {
  public:
    X11Capture();
    ~X11Capture() override;
    X11Capture(const X11Capture&) = delete;
    X11Capture& operator=(const X11Capture&) = delete;

    // Probes X11 connectivity and active primary monitor geometry/refresh rate.
    CaptureProbeInfo probe() const;

    PictureStartResult start(const CaptureCallbacks& callbacks) override;
    void stopProduction() override;
    void stop() override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
