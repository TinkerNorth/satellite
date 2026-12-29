// SPDX-License-Identifier: MIT
#pragma once

#include "core/lease_book.h"
#include "driver/swapchain.h"
#include "driver/wdf.h"
#include "frames/ring_mailbox.h"

#include <atomic>
#include <memory>
#include <utility>

namespace satdisplay::driver {

class Monitor {
  public:
    Monitor(const DisplaySpec& spec, std::shared_ptr<frames::RingMailbox> mailbox)
        : spec_(spec), mailbox_(std::move(mailbox)) {}
    ~Monitor();

    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    const DisplaySpec& spec() const { return spec_; }

    NTSTATUS assign(const IDARG_IN_SETSWAPCHAIN& swapchain);
    void unassign();
    bool quiesce();

  private:
    DisplaySpec spec_;
    const std::shared_ptr<frames::RingMailbox> mailbox_;
    std::atomic<SwapchainWorker*> worker_{nullptr};
};

} // namespace satdisplay::driver
