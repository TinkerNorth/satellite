// SPDX-License-Identifier: MIT
#include "frames/ring_publisher.h"

#include <utility>

namespace satdisplay::frames {

RingPublisher::RingPublisher(std::shared_ptr<RingMailbox> mailbox, const LUID adapter,
                             const bool onGpu)
    : mailbox_(std::move(mailbox)), adapter_(adapter), onGpu_(onGpu), worker_(mailbox_->enlist()) {}

RingPublisher::~RingPublisher() { mailbox_->leave(worker_); }

void RingPublisher::observe(ID3D11Texture2D& texture) {
    D3D11_TEXTURE2D_DESC desc{};
    texture.GetDesc(&desc);
    const RingShape shown{adapter_, desc.Width, desc.Height, desc.Format};
    if (shown_ && sameShape(*shown_, shown)) { return; }
    shown_ = shown;
    mailbox_->observe(worker_, ShownFrames{shown, onGpu_});
}

void RingPublisher::attach(ID3D11Device& device) {
    writer_.reset();
    const std::shared_ptr<FrameRing> ring = mailbox_->ringFor(worker_, seenVersion_);
    if (ring == nullptr || !ring->live()) { return; }
    if (onGpu_) { writer_ = RingWriter::open(ring, device); }
    if (writer_ == nullptr) { ring->end(RingEnd::Changed); }
}

void RingPublisher::frame(ID3D11Device& device, ID3D11DeviceContext& context,
                          ID3D11Texture2D& texture, const FrameTimes& times) {
    observe(texture);
    if (mailbox_->version() != seenVersion_) { attach(device); }
    if (writer_ != nullptr && writer_->write(context, texture, times) == Written::Changed) {
        writer_->ring().end(RingEnd::Changed);
        writer_.reset();
    }
}

} // namespace satdisplay::frames
