// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure lock-free SPSC rings carrying encoded PC sound packets and cursor updates
// between audio/capture producers and the ScreenSend thread (zero net/OS deps).
#pragma once

#include "core/screen/media_wire.h"
#include "core/spsc_ring.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <span>

namespace satellite::screen {

struct SoundPacket {
    static constexpr size_t MAX_BYTES = 1200;
    std::array<uint8_t, MAX_BYTES> bytes{};
    uint16_t size = 0;
    uint8_t channels = 2U;
    std::chrono::steady_clock::time_point capturedAt;
    std::span<const uint8_t> packet() const noexcept { return {bytes.data(), size}; }
};
using SoundRing = SpscRing<SoundPacket, 64>;

struct CursorPacket {
    static constexpr size_t MAX_SHAPE_CHUNK_BYTES = 1100;
    CursorHeader header{};
    std::array<uint8_t, MAX_SHAPE_CHUNK_BYTES> shapeBytes{};
    uint16_t shapeSize = 0;
    std::span<const uint8_t> shapeChunk() const noexcept { return {shapeBytes.data(), shapeSize}; }
};
using CursorRing = SpscRing<CursorPacket, 32>;

} // namespace satellite::screen
