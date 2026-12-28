// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__linux__)

#include "platform/linux/screen/linux_encode_pipeline.h"

#include "core/tracked_mutex.h"

#include <poll.h>
#include <unistd.h>

#include <chrono>

namespace satellite::screen::linuxos {

bool LinuxEncodePipeline::start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec,
                                IPictureSink& sink, std::string& errorDetail) {
    stop();
    auto* linuxHub = static_cast<LinuxDisplayCaptureHub*>(hub.nativeHubPointer());
    if (linuxHub == nullptr) {
        errorDetail = "Incompatible capture hub for LinuxEncodePipeline.";
        return false;
    }
    hub_ = linuxHub;
    spec_ = spec;
    sink_ = &sink;
    targetBps_.store(spec.initialBps, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&LinuxEncodePipeline::workerLoop, this);
    return true;
}

void LinuxEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
    hub_ = nullptr;
    sink_ = nullptr;
}

void LinuxEncodePipeline::workerLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    uint64_t lastSeq = 0ULL;
    while (!stopRequested_.load(std::memory_order_acquire)) {
        uint32_t slotIdx = 0U;
        CapturedFrameSlotMeta meta;
        int dmabufFd = -1;
        int fenceFd = -1;
        if (!hub_->acquireLatestSlot(lastSeq, slotIdx, meta, dmabufFd, fenceFd)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }
        if (fenceFd >= 0) {
            pollfd pfd{};
            pfd.fd = fenceFd;
            pfd.events = POLLIN;
            (void)::poll(&pfd, 1U, 16);
            ::close(fenceFd);
        }
        if (dmabufFd >= 0) ::close(dmabufFd);
        lastSeq = meta.seq.load(std::memory_order_relaxed);
        hub_->releaseSlot(slotIdx);
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::linuxos

#endif
