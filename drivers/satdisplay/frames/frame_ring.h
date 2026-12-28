// SPDX-License-Identifier: MIT
#pragma once

#include "core/screen/satdisplay_protocol.h"
#include "frames/com_ptr.h"

#include <windows.h>

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <memory>

namespace satdisplay::frames {

struct RingShape {
    LUID adapter{};
    std::uint32_t width{};
    std::uint32_t height{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
};

bool sameShape(const RingShape& one, const RingShape& other);

class FrameRing {
  public:
    static std::shared_ptr<FrameRing> make(const RingShape& shape, std::uint64_t generation);
    ~FrameRing();

    FrameRing(const FrameRing&) = delete;
    FrameRing& operator=(const FrameRing&) = delete;

    const RingShape& shape() const { return shape_; }
    std::uint64_t generation() const { return generation_; }
    HANDLE texture(const std::uint32_t slot) const { return textures_[slot]; }
    FramePage& page() const { return *page_; }

    bool grant(HANDLE process, FramesReply& reply) const;
    void signal() const;
    void end(RingEnd why) const;
    bool live() const;

  private:
    FrameRing(const RingShape& shape, const std::uint64_t generation)
        : shape_(shape), generation_(generation) {}

    bool makeTextures();
    bool makePage();

    const RingShape shape_;
    const std::uint64_t generation_;
    ComPtr<ID3D11Device> device_;
    std::array<ComPtr<ID3D11Texture2D>, FRAME_SLOTS> owned_{};
    std::array<HANDLE, FRAME_SLOTS> textures_{};
    HANDLE section_{nullptr};
    FramePage* page_{nullptr};
    HANDLE event_{nullptr};
};

} // namespace satdisplay::frames
