// SPDX-License-Identifier: MIT
#include "driver/monitor.h"

namespace satdisplay::driver {

namespace {

constexpr DWORD WORKER_STOP_MS = 500;

void stopOrAbandon(SwapchainWorker* const worker) {
    if (worker == nullptr) { return; }
    if (worker->stopWithin(WORKER_STOP_MS)) {
        SwapchainWorker::release(worker);
    } else {
        SwapchainWorker::abandon(worker);
    }
}

} // namespace

Monitor::~Monitor() { stopOrAbandon(worker_.exchange(nullptr, std::memory_order_acq_rel)); }

NTSTATUS Monitor::assign(const IDARG_IN_SETSWAPCHAIN& swapchain) {
    SwapchainWorker* const worker =
        SwapchainWorker::start(swapchain.hSwapChain, swapchain.hNextSurfaceAvailable,
                               swapchain.RenderAdapterLuid, mailbox_);
    if (worker == nullptr) { return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN; }
    stopOrAbandon(worker_.exchange(worker, std::memory_order_acq_rel));
    worker->commit(true);
    return STATUS_SUCCESS;
}

void Monitor::unassign() { stopOrAbandon(worker_.exchange(nullptr, std::memory_order_acq_rel)); }

bool Monitor::quiesce() {
    SwapchainWorker* const worker = worker_.exchange(nullptr, std::memory_order_acq_rel);
    if (worker == nullptr) { return true; }
    if (worker->stopWithin(WORKER_STOP_MS)) {
        SwapchainWorker::release(worker);
        return true;
    }
    SwapchainWorker* expected = nullptr;
    if (!worker_.compare_exchange_strong(expected, worker, std::memory_order_acq_rel)) {
        SwapchainWorker::abandon(worker);
    }
    return false;
}

} // namespace satdisplay::driver
