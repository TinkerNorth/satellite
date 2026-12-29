// SPDX-License-Identifier: LGPL-3.0-or-later

// The lane's send thread: the one owner of every stream's sending half (native media
// lanes and an active Cast WebRTC lane), and the only code that seals outgoing
// datagrams. Per frame and per datagram it takes no lock, allocates nothing and logs nothing.
#pragma once

#include "net/cast_rtp_sender.h"
#include "net/screen_lanes.h"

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
    explicit ScreenSender(const Shared& shared)
        : shared_(shared), batch_(shared_.socket, shared_.counters),
          castSender_(CastRtpSender::Host{batch_, shared_.counters, shared_.changed, this,
                                          &ScreenSender::serveOthersThunk}) {}

    void run() noexcept;

  private:
    using Clock = ScreenLane::Clock;
    struct Flight {
        const PictureRing::Cell& cell;
        ShardPlan plan;
        uint32_t parityShards = 0;
        uint8_t flags = 0;
    };

    static void serveOthersThunk(void* owner, const CastLane* flyingCast) noexcept {
        static_cast<ScreenSender*>(owner)->serveOthers(nullptr, flyingCast);
    }

    std::optional<Clock::time_point> pass() noexcept;
    ScreenLane* laneOf(uint32_t streamId) const noexcept;
    CastLane* castLaneOf(uint64_t castId) const noexcept;

    bool takeInbound(size_t limit) noexcept;
    bool hearsNow(const LaneInbound& in) const noexcept;
    void serveOthers(const ScreenLane* flyingNative, const CastLane* flyingCast) noexcept;
    void hear(ScreenLane& lane, const LaneInbound& in) noexcept;
    void handleReport(ScreenLane& lane, const ReportMessage& report, uint64_t packetNumber,
                      Clock::time_point arrivedAt) noexcept;
    void turn(ScreenLane& lane) noexcept;
    void obey(ScreenLane& lane) noexcept;
    void apply(ScreenLane& lane, const LifeEffects& effects) noexcept;
    void prove(ScreenLane& lane, const LaneInbound& in, bool newest) noexcept;
    void sendProbe(ScreenLane& lane, const MediaAddress& to, uint16_t probeId,
                   size_t datagramBytes) noexcept;
    void sendSound(ScreenLane& lane) noexcept;
    void sendCursor(ScreenLane& lane) noexcept;
    void answerPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void continueFlight(ScreenLane& lane, LanePicture& picture) noexcept;
    void orderPicture(ScreenLane& lane, LanePicture& picture) noexcept;
    void refuse(ScreenLane& lane, LanePicture& picture, SendController::Refused why) noexcept;
    void leaveOut(ScreenLane& lane, LanePicture& picture) noexcept;
    void sizeSendBuffer() noexcept;
    void sendFrame(ScreenLane& lane, LanePicture& picture, const PictureRing::Cell& cell) noexcept;
    void finishFlight(ScreenLane& lane, LanePicture& picture, const PictureRing::Cell& cell,
                      const ShardPlan& plan, uint32_t parityShards, uint64_t startUs,
                      uint64_t orderedUs, uint64_t lastPacketNumber, uint64_t paceBps) noexcept;
    void sendShard(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    void sendShardRange(ScreenLane& lane, const Flight& flight, uint32_t firstShard,
                        uint32_t endShard, uint64_t& lastPacketNumber, uint64_t* bytesSent,
                        bool serveBetweenBatches) noexcept;
    void sendRepair(ScreenLane& lane, const RepairOrder& order) noexcept;
    void addData(ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    void addParity(ScreenLane& lane, const Flight& flight, uint32_t block, uint32_t row) noexcept;
    void addParityRun(ScreenLane& lane, const Flight& flight, uint32_t block, uint32_t firstRow,
                      uint32_t count, uint64_t* lastPacketNumber, uint64_t* bytesSent,
                      uint32_t* repairCounter, bool serveBetweenBatches) noexcept;
    void publishStatus(ScreenLane& lane) noexcept;

    void add(ScreenLane& lane, size_t messageBytes) noexcept;
    void addTo(ScreenLane& lane, const MediaAddress& to, size_t messageBytes) noexcept;
    size_t encodeShardHeader(const ScreenLane& lane, const Flight& flight, uint32_t shard) noexcept;
    size_t encodeShardHeaderInto(const ScreenLane& lane, const Flight& flight, uint32_t shard,
                                 std::span<uint8_t> dst) noexcept;

    static constexpr size_t INBOUND_IN_A_PASS = 64;
    static constexpr size_t INBOUND_IN_A_FLIGHT = 16;
    static constexpr size_t SEND_BUFFER_MIN = size_t{2} * 1024 * 1024;
    static constexpr std::chrono::milliseconds LONGEST_WAIT{500};

    Shared shared_;
    SenderBatch batch_;
    CastRtpSender castSender_;
    size_t sendBufferAsked_ = 0;
    size_t rrNative_ = 0;
    size_t rrCast_ = 0;
    const ScreenLane* flying_ = nullptr;
    const CastLane* flyingCast_ = nullptr;
};

} // namespace satellite::screen
