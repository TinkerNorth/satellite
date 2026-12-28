// SPDX-License-Identifier: MIT
#pragma once

#include "frames/ring_mailbox.h"
#include "frames/ring_writer.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace satdisplay::frames {

class RingPublisher {
  public:
    RingPublisher(std::shared_ptr<RingMailbox> mailbox, LUID adapter, bool onGpu);
    ~RingPublisher();

    RingPublisher(const RingPublisher&) = delete;
    RingPublisher& operator=(const RingPublisher&) = delete;

    void frame(ID3D11Device& device, ID3D11DeviceContext& context, ID3D11Texture2D& texture,
               const FrameTimes& times);

    bool writing() const { return writer_ != nullptr; }

  private:
    void observe(ID3D11Texture2D& texture);
    void attach(ID3D11Device& device);

    const std::shared_ptr<RingMailbox> mailbox_;
    const LUID adapter_;
    const bool onGpu_;
    const std::uint64_t worker_;
    std::uint64_t seenVersion_{0};
    std::optional<RingShape> shown_;
    std::unique_ptr<RingWriter> writer_;
};

} // namespace satdisplay::frames
