// SPDX-License-Identifier: MIT
#pragma once

#include "frames/frame_ring.h"

#include <dxgi.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace satdisplay::frames {

enum class Written : std::uint8_t { Published, Dropped, Changed };

struct FrameTimes {
    std::uint64_t acquiredQpc{};
    std::uint64_t presentQpc{};
    std::uint64_t frameNumber{};
    std::uint32_t colorSpace{};
    std::uint16_t sdrWhiteNits{80};
    std::uint16_t peakNits{};
};

struct SlotOrder {
    std::array<std::uint32_t, FRAME_SLOTS> slots{};
    std::uint32_t count{};
};
SlotOrder writeOrder(const std::array<std::uint64_t, FRAME_SLOTS>& written);

class RingWriter {
  public:
    static std::unique_ptr<RingWriter> open(const std::shared_ptr<FrameRing>& ring,
                                            ID3D11Device& device);

    Written write(ID3D11DeviceContext& context, ID3D11Texture2D& frame, const FrameTimes& times);

    FrameRing& ring() const { return *ring_; }

    RingWriter(const RingWriter&) = delete;
    RingWriter& operator=(const RingWriter&) = delete;
    ~RingWriter() = default;

  private:
    explicit RingWriter(std::shared_ptr<FrameRing> ring) : ring_(std::move(ring)) {}

    bool fits(ID3D11Texture2D& frame) const;
    std::optional<std::uint32_t> claimSlot();

    const std::shared_ptr<FrameRing> ring_;
    std::array<ComPtr<ID3D11Texture2D>, FRAME_SLOTS> textures_{};
    std::array<ComPtr<IDXGIKeyedMutex>, FRAME_SLOTS> mutexes_{};
    std::array<std::uint64_t, FRAME_SLOTS> written_{};
    std::uint64_t sequence_{0};
};

} // namespace satdisplay::frames
