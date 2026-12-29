// SPDX-License-Identifier: LGPL-3.0-or-later

// The lane's send thread: the one owner of every stream's sending half (native media
// lanes and an active Cast WebRTC lane), and the only code that seals outgoing
// datagrams. Per frame and per datagram it takes no lock, allocates nothing and logs nothing.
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
        const CastLaneTable& castTable;
        LaneInboundRing& inbound;
        LaneCounters& counters;
        TimedWake& wake;
        PassCount& pass;
        const std::atomic<bool>& stopping;
        GfMultiplyAdd parityKernel;
        PictureLink::Wake changed;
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
    CastLane* castLaneOf(uint64_t castId) const noexcept;

    // At most `limit` datagrams. True when there are more.
    bool takeInbound(size_t limit) noexcept;
    bool hearsNow(const LaneInbound& in) const noexcept;
    // What must not wait for the rest of a flight: every stream's sound, and what the
    // viewers said.
    void serveOthers(const ScreenLane* flyingNative, const CastLane* flyingCast) noexcept;
    void hear(ScreenLane& lane, const LaneInbound& in) noexcept;
    void handleReport(ScreenLane& lane, const ReportMessage& report, uint64_t packetNumber,
                      Clock::time_point arrivedAt) noexcept;
    void hearCastRtcp(CastLane& lane, const LaneInbound& in) noexcept;
    void turn(ScreenLane& lane) noexcept;
    void turnCast(CastLane& lane) noexcept;
    void obey(ScreenLane& lane) noexcept;
    void obeyCast(CastLane& lane, uint64_t nowUs) noexcept;
    void apply(ScreenLane& lane, const LifeEffects& effects) noexcept;
    void prove(ScreenLane& lane, const LaneInbound& in, bool newest) noexcept;
    void sendProbe(ScreenLane& lane, const MediaAddress& to, uint16_t probeId,
                   size_t datagramBytes) noexcept;
    void sendSound(ScreenLane& lane) noexcept;
    void sendCursor(ScreenLane& lane) noexcept;
    void sendCastDtls(CastLane& lane) noexcept;
    void sendCastSr(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to,
                    uint64_t nowUs) noexcept;
    void sendCastSound(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to) noexcept;
    void answerPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void continueFlight(ScreenLane& lane, LanePicture& picture) noexcept;
    void answerCastPicture(CastLane& lane, LanePicture& picture, net::SrtpSession& sealer,
                           const MediaAddress& to) noexcept;
    void continueCastFlight(CastLane& lane, LanePicture& picture, const MediaAddress& to) noexcept;
    void finishCastFlight(CastLane& lane, LanePicture& picture, uint32_t frame, uint32_t refFrame,
                          uint32_t totalPackets, uint32_t totalWireBytes, uint16_t lastTwcc,
                          uint32_t rtpTimestamp, uint64_t startUs, uint64_t captureUs,
                          uint64_t orderedUs, bool changed, uint64_t paceBps) noexcept;
    void orderPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void orderCastPicture(CastLane& lane, LanePicture& picture) noexcept;
    void refuse(ScreenLane& lane, LanePicture& picture, SendController::Refused why) noexcept;
    void refuseCast(CastLane& lane, LanePicture& picture, SendController::Refused why) noexcept;
    void leaveOut(ScreenLane& lane, LanePicture& picture) noexcept;
    void leaveOutCast(CastLane& lane, LanePicture& picture) noexcept;
    void sizeSendBuffer() noexcept;
    void sendFrame(ScreenLane& lane, LanePicture& picture, const PictureRing::Cell& cell) noexcept;
    void finishFlight(ScreenLane& lane, LanePicture& picture, const PictureRing::Cell& cell,
                      const ShardPlan& plan, uint32_t parityShards, uint64_t startUs,
                      uint64_t orderedUs, uint64_t lastPacketNumber, uint64_t paceBps) noexcept;
    void sendShard(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    void sendShardRange(ScreenLane& lane, const Flight& flight, uint32_t firstShard,
                        uint32_t endShard, uint64_t& lastPacketNumber, uint64_t* bytesSent,
                        bool serveBetweenBatches) noexcept;
    void sendCastFrame(CastLane& lane, LanePicture& picture, const PictureRing::Cell& cell,
                       net::SrtpSession& sealer, const MediaAddress& to) noexcept;
    void sendRepair(ScreenLane& lane, const RepairOrder& order) noexcept;
    void addData(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    void addParity(ScreenLane& lane, const Flight& flight, uint32_t block, uint32_t row) noexcept;
    void addParityRun(ScreenLane& lane, const Flight& flight, uint32_t block, uint32_t firstRow,
                      uint32_t count, uint64_t* lastPacketNumber, uint64_t* bytesSent,
                      uint32_t* repairCounter, bool serveBetweenBatches) noexcept;
    void publishStatus(ScreenLane& lane) noexcept;
    void publishCastStatus(CastLane& lane) noexcept;

    // The batch: `message` is where the next datagram's message goes, `add` seals it
    // as `messageBytes` long, and a full batch leaves by itself.
    std::span<uint8_t> message() noexcept;
    void add(ScreenLane& lane, size_t messageBytes) noexcept; // to the proven address
    void addTo(ScreenLane& lane, const MediaAddress& to, size_t messageBytes) noexcept;
    void addRaw(const MediaAddress& to, std::span<const uint8_t> datagram,
                CastLane* castStatusLane = nullptr) noexcept;
    void flush() noexcept;
    size_t encodeShardHeader(const ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    size_t encodeShardHeaderInto(const ScreenLane& lane, const Flight& flight, uint32_t shard,
                                 std::span<uint8_t> dst) noexcept;

    static constexpr size_t BATCH = 32;
    static constexpr size_t INBOUND_IN_A_PASS = 64;
    static constexpr size_t INBOUND_IN_A_FLIGHT = 16; // after each batch of it
    static constexpr uint64_t CAST_SR_INTERVAL_US = 1'000'000;
    static constexpr uint64_t CAST_NACK_MIN_AGE_US = 250'000;
    static constexpr uint64_t CAST_NACK_MAX_AGE_US = 600'000;
    // What all streams together ask the system for at least (LIVE-SAT-7: 2 MiB).
    static constexpr size_t SEND_BUFFER_MIN = size_t{2} * 1024 * 1024;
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
    size_t sendBufferAsked_ = 0;
    size_t rrNative_ = 0;
    size_t rrCast_ = 0;
    const ScreenLane* flying_ = nullptr; // whose flight is between two batches
    const CastLane* flyingCast_ = nullptr;
};

} // namespace satellite::screen
