// SPDX-License-Identifier: LGPL-3.0-or-later

// Direct Wayland zero-copy capture via `ext-image-copy-capture-v1`
// (`ext_image_copy_capture_manager_v1` + `ext_output_image_capture_source_manager_v1`
// + `zwp_linux_dmabuf_v1` + `wp_linux_drm_syncobj_manager_v1`), with automatic
// `wl_shm` memfd fallback and explicit/implicit DMA-BUF fence synchronization.
//
// 100% runtime `dlopen("libwayland-client.so.0")` and optional `libgbm.so.1` —
// zero compile-time Wayland protocol headers and zero link-time dependencies.
#pragma once

#include "core/screen/linux_zerocopy_ladder.h"
#include "platform/linux/screen/linux_capture.h"

#include <memory>
#include <string>
#include <vector>

namespace satellite::screen::linuxos {

struct WaylandImageCopyProbe {
    bool waylandReachable = false;
    bool supported = false;
    bool hasDmaBuf = false;
    bool hasExplicitSyncObj = false;
    bool hasShm = false;
    std::vector<std::string> outputNames;
};

// Lightweight non-interactive Wayland registry probe.
WaylandImageCopyProbe probeWaylandExtImageCopyCapture();

class WaylandImageCopyCapture final : public ILinuxCapture {
  public:
    WaylandImageCopyCapture();
    ~WaylandImageCopyCapture() override;
    WaylandImageCopyCapture(const WaylandImageCopyCapture&) = delete;
    WaylandImageCopyCapture& operator=(const WaylandImageCopyCapture&) = delete;

    // Optional target Wayland output name (e.g. "SAT-VD-1", "HEADLESS-1", "DP-1").
    void setTargetOutputName(std::string outputName) { targetOutputName_ = std::move(outputName); }
    void setPreferDmaBuf(bool prefer) noexcept { preferDmaBuf_ = prefer; }
    void setIncludeCursor(bool include) noexcept { includeCursor_ = include; }

    // Records an encoder DMA-BUF import failure to drive the 3-strike zero-copy
    // demotion ladder cleanly without killing the stream.
    bool notifyDmaBufImportFailure() noexcept;
    void notifyFrameSuccess() noexcept;
    LinuxCapturePath activeCapturePath() const noexcept;

    PictureStartResult start(const CaptureCallbacks& callbacks) override;
    void stopProduction() override;
    void stop() override;

  private:
    std::string targetOutputName_;
    bool preferDmaBuf_ = true;
    bool includeCursor_ = true;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
