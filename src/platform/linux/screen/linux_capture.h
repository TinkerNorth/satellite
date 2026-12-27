// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal capture abstraction shared by Wayland Portal+PipeWire and X11
// MIT-SHM/XDamage capture backends.
#pragma once

#include "core/screen/picture_port.h"
#include "platform/linux/screen/linux_pixel_convert.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace satellite::screen::linuxos {

inline constexpr uint64_t DRM_MODIFIER_LINEAR = 0ULL;
inline constexpr uint64_t DRM_MODIFIER_INVALID = 0x00FFFFFFFFFFFFFFULL;

struct CapturedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t drmFormat = FOURCC_XRGB8888;
    uint64_t drmModifier = DRM_MODIFIER_LINEAR;

    bool isDmaBuf = false;
    uint32_t numPlanes = 0;
    std::array<int, 4> dmaBufFd = {-1, -1, -1, -1};
    std::array<uint32_t, 4> planeOffset{};
    std::array<uint32_t, 4> planeStride{};
    // Zero-allocation return hook for held PipeWire DMA-BUF PwBuffer* pointers
    // (replaces per-frame shared_ptr<void>).
    using BufferReturnFn = void (*)(void* ctx, void* token) noexcept;
    BufferReturnFn bufferReturnFn = nullptr;
    void* bufferReturnCtx = nullptr;
    void* bufferReturnToken = nullptr;

    void releaseBuffer() noexcept {
        if (bufferReturnFn != nullptr && bufferReturnToken != nullptr) {
            bufferReturnFn(bufferReturnCtx, bufferReturnToken);
        }
        bufferReturnFn = nullptr;
        bufferReturnCtx = nullptr;
        bufferReturnToken = nullptr;
    }

    // CPU-accessible frame data (MemFd/MemPtr/X11 SHM/XGetImage).
    const uint8_t* data = nullptr;
    size_t dataSize = 0;
    uint32_t stride = 0;

    std::chrono::steady_clock::time_point capturedAt{};
    uint64_t sequence = 0;
};

struct CaptureCallbacks {
    // Called on the capture thread while the frame buffer/fd is valid.
    std::function<void(const CapturedFrame&)> onFrame;
    std::function<void(bool)> onBlocked;
    std::function<void(int64_t)> onFailed;
    std::function<void()> onModeChanged;
};

struct CaptureProbeInfo {
    bool available = false;
    bool hasDisplay = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    std::string drmRenderNode;
};

class ILinuxCapture {
  public:
    virtual ~ILinuxCapture() = default;
    virtual PictureStartResult start(const CaptureCallbacks& callbacks) = 0;
    // Stops frame production and marks buffer return hooks inactive while keeping
    // returner contexts alive until consumers finish releasing held buffers, before stop().
    virtual void stopProduction() {}
    virtual void stop() = 0;
};

// Best-effort lookup of the /dev/dri/renderD* node backing a connected display
// connector in /sys/class/drm so multi-GPU VA-API selection prefers the
// capture GPU. Returns empty string if undetectable.
std::string detectConnectedDrmRenderNode();

} // namespace satellite::screen::linuxos
