// SPDX-License-Identifier: LGPL-3.0-or-later

// The lane's send thread: the one owner of every stream's sending half, and the
// only code that seals a datagram, so a packet number is never used twice. Per
// frame and per datagram it takes no lock, allocates nothing and logs nothing.
#pragma once

#include "net/screen_lanes.h"

#include <array>
#include <cstdint>
#include <span>

namespace satellite::screen {

class ScreenSender {
  public:
    struct Shared {
        IMediaSocket& socket;
        const LaneTable& table;
        LaneInboundRing& inbound;
        LaneCounters& counters;
        TimedWake& wake;
        PassCount& pass;
        const std::atomic<bool>& stopping;
        GfMultiplyAdd parityKernel;
        PictureLink::Wake closed;
    };
    explicit ScreenSender(const Shared& shared) : shared_(shared) {}

    void run() noexcept;

  private:
    using Clock = ScreenLane::Clock;
    struct Flight {
        const PictureRing::Cell& cell;
        ShardPlan plan;
        uint32_t parityShards = 0;
        uint8_t flags = 0;
    };

    // One look at everything. When the next one is due, or nothing while there is
    // no stream.
    std::optional<Clock::time_point> pass() noexcept;
    ScreenLane* laneOf(uint32_t streamId) const noexcept;

    void takeInbound() noexcept;
    void hear(ScreenLane& lane, const LaneInbound& in) noexcept;
    void turn(ScreenLane& lane) noexcept;
    void obey(ScreenLane& lane) noexcept;
    void apply(ScreenLane& lane, const LifeEffects& effects) noexcept;
    void sendSound(ScreenLane& lane) noexcept;
    void answerPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void orderPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void sendFrame(ScreenLane& lane, const PictureRing::Cell& cell) noexcept;
    void sendRepair(ScreenLane& lane, const RepairOrder& order) noexcept;
    void addData(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    void addParity(ScreenLane& lane, const Flight& flight, uint32_t block, uint32_t row) noexcept;
    void publishStatus(ScreenLane& lane) noexcept;

    // The batch: `message` is where the next datagram's message goes, `add` seals it
    // as `messageBytes` long, and a full batch leaves by itself.
    std::span<uint8_t> message() noexcept;
    void add(ScreenLane& lane, size_t messageBytes) noexcept;
    void flush() noexcept;
    size_t encodeShardHeader(const ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;

    static constexpr size_t BATCH = 32;
    // More than any frame's interval worth waiting for: what is left then is given
    // up as lost, and parity or a report answers it.
    static constexpr std::chrono::milliseconds NO_ROOM_LIMIT{10};
    // Turns stay visible to the watchdog while a stream is live.
    static constexpr std::chrono::milliseconds LONGEST_WAIT{500};

    Shared shared_;
    std::array<std::array<uint8_t, MEDIA_DATAGRAM_MAX_BYTES>, BATCH> buffers_{};
    std::array<OutgoingDatagram, BATCH> batch_{};
    size_t batched_ = 0;
    bool stuck_ = false; // the socket had no room for as long as a flight waits
    uint64_t lastPacketNumber_ = 0;
};

} // namespace satellite::screen
