// SPDX-License-Identifier: MIT
#include "frames/ring_mailbox.h"

#include <new>
#include <utility>

namespace satdisplay::frames {

std::optional<ShownFrames> RingMailbox::shown() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return shown_;
}

std::shared_ptr<FrameRing> RingMailbox::takeRing() {
    version_.fetch_add(1, std::memory_order_acq_rel);
    return std::exchange(ring_, nullptr);
}

void RingMailbox::offer(const std::shared_ptr<FrameRing>& ring) {
    std::shared_ptr<FrameRing> before;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        before = takeRing();
        ring_ = ring;
    }
    if (before != nullptr) { before->end(RingEnd::Closed); }
}

bool RingMailbox::close(const std::uint64_t generation) {
    std::shared_ptr<FrameRing> closed;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (ring_ == nullptr || ring_->generation() != generation) { return false; }
        closed = takeRing();
    }
    closed->end(RingEnd::Closed);
    return true;
}

void RingMailbox::end(const RingEnd why) {
    std::shared_ptr<FrameRing> ended;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (ring_ == nullptr) { return; }
        ended = takeRing();
    }
    ended->end(why);
}

std::uint64_t RingMailbox::enlist() {
    const std::lock_guard<std::mutex> lock(mutex_);
    shown_.reset();
    version_.fetch_add(1, std::memory_order_acq_rel);
    return ++newestWorker_;
}

std::shared_ptr<FrameRing> RingMailbox::ringFor(const std::uint64_t worker,
                                                std::uint64_t& seenVersion) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    seenVersion = version_.load(std::memory_order_relaxed);
    return worker == newestWorker_ ? ring_ : nullptr;
}

void RingMailbox::observe(const std::uint64_t worker, const ShownFrames& shown) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (worker == newestWorker_) { shown_ = shown; }
}

void RingMailbox::leave(const std::uint64_t worker) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (worker == newestWorker_) { shown_.reset(); }
}

std::shared_ptr<FrameMailboxes> makeMailboxes() {
    try {
        return std::make_shared<FrameMailboxes>();
    } catch (const std::bad_alloc&) { return nullptr; }
}

std::shared_ptr<RingMailbox> mailboxOf(const std::shared_ptr<FrameMailboxes>& mailboxes,
                                       const std::uint32_t connector) {
    return {mailboxes, &mailboxes->connectors[connector]};
}

} // namespace satdisplay::frames
