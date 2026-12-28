// SPDX-License-Identifier: MIT
#pragma once

#include "frames/frame_ring.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace satdisplay::frames {

struct ShownFrames {
    RingShape shape;
    bool onGpu{};
};

class RingMailbox {
  public:
    std::optional<ShownFrames> shown() const;
    void offer(const std::shared_ptr<FrameRing>& ring);
    bool close(std::uint64_t generation);
    void end(RingEnd why);

    std::uint64_t enlist();
    std::uint64_t version() const { return version_.load(std::memory_order_acquire); }
    std::shared_ptr<FrameRing> ringFor(std::uint64_t worker, std::uint64_t& seenVersion) const;
    void observe(std::uint64_t worker, const ShownFrames& shown);
    void leave(std::uint64_t worker);

  private:
    std::shared_ptr<FrameRing> takeRing();

    mutable std::mutex mutex_;
    std::shared_ptr<FrameRing> ring_;
    std::optional<ShownFrames> shown_;
    std::uint64_t newestWorker_{0};
    std::atomic<std::uint64_t> version_{0};
};

struct FrameMailboxes {
    std::array<RingMailbox, MAX_DISPLAYS> connectors;
};

std::shared_ptr<FrameMailboxes> makeMailboxes();
std::shared_ptr<RingMailbox> mailboxOf(const std::shared_ptr<FrameMailboxes>& mailboxes,
                                       std::uint32_t connector);

} // namespace satdisplay::frames
