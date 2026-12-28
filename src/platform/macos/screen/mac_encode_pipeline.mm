// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__APPLE__)
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_encode_pipeline.h"

#include "core/tracked_mutex.h"

#include <chrono>

namespace satellite::screen::macos {

bool MacEncodePipeline::start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec,
                              IPictureSink& sink, std::string& errorDetail) {
    stop();
    auto* macHub = static_cast<MacDisplayCaptureHub*>(hub.nativeHubPointer());
    if (macHub == nullptr) {
        errorDetail = "Incompatible capture hub for MacEncodePipeline.";
        return false;
    }
    hub_ = macHub;
    spec_ = spec;
    sink_ = &sink;
    targetBps_.store(spec.initialBps, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&MacEncodePipeline::workerLoop, this);
    return true;
}

void MacEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
    hub_ = nullptr;
    sink_ = nullptr;
}

void MacEncodePipeline::workerLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    uint64_t lastSeq = 0ULL;
    while (!stopRequested_.load(std::memory_order_acquire)) {
        uint32_t slotIdx = 0U;
        CapturedFrameSlotMeta meta;
        CVPixelBufferRef buf = nullptr;
        if (!hub_->acquireLatestSlot(lastSeq, slotIdx, meta, buf)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }
        if (buf != nullptr) CVPixelBufferRelease(buf);
        lastSeq = meta.seq.load(std::memory_order_relaxed);
        hub_->releaseSlot(slotIdx);
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::macos

#endif
