// SPDX-License-Identifier: LGPL-3.0-or-later

// Non-virtual Cast WebRTC RTP/SRTP/RTCP/DTLS sender helper embedded inside
// ScreenSender on ThreadRole::ScreenSend. Zero locks, zero steady-state allocs.
#pragma once

#include "net/screen_lanes.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <span>

namespace satellite::screen {

inline PictureOrder pictureOrderFrom(const FrameOrder& order, uint64_t bitsPerSecond) noexcept {
    PictureOrder out;
    switch (order.kind) {
    case FrameKind::Skip:
    case FrameKind::Predicted:
        out.kind = PictureOrderKind::Next;
        break;
    case FrameKind::Repair:
        out.kind = PictureOrderKind::Repair;
        break;
    case FrameKind::Keyframe:
        out.kind = PictureOrderKind::Keyframe;
        break;
    case FrameKind::Again:
        out.kind = PictureOrderKind::Again;
        break;
    }
    out.frame = order.frame;
    out.refFrame = order.refFrame;
    out.targetBytes = order.targetBytes;
    out.maxBytes = order.maxBytes;
    out.bitsPerSecond = bitsPerSecond;
    return out;
}

class SenderBatch {
  public:
    using Clock = ScreenLane::Clock;
    static constexpr size_t BATCH = 32;
    static constexpr std::chrono::milliseconds NO_ROOM_LIMIT{10};

    SenderBatch(IMediaSocket& socket, LaneCounters& counters) noexcept
        : socket_(socket), counters_(counters) {}

    size_t size() const noexcept { return batched_; }
    bool full() const noexcept { return batched_ == BATCH; }
    size_t room() const noexcept { return BATCH - batched_; }

    std::span<uint8_t> slotBuffer(size_t index) noexcept { return std::span(buffers_[index]); }
    std::span<uint8_t> currentBuffer() noexcept { return std::span(buffers_[batched_]); }
    std::span<uint8_t> message() noexcept {
        return std::span(buffers_[batched_]).subspan(MEDIA_CLEAR_HEADER_BYTES,
                                                     MEDIA_INNER_MAX_BYTES);
    }

    void pushSealed(const MediaAddress& to, std::span<const uint8_t> datagram) noexcept {
        batch_[batched_] = {to, datagram};
        batched_++;
    }

    void commitCurrent(const MediaAddress& to, size_t len,
                       CastLane* castStatusLane = nullptr) noexcept {
        batch_[batched_] = {to, std::span(buffers_[batched_]).first(len)};
        batched_++;
        if (castStatusLane != nullptr) {
            castStatusLane->status.bytesSent.fetch_add(len, std::memory_order_relaxed);
        }
        count(counters_.bytesSent, len);
        if (batched_ == BATCH) flush();
    }

    void addRaw(const MediaAddress& to, std::span<const uint8_t> datagram,
                CastLane* castStatusLane = nullptr) noexcept {
        if (datagram.empty() || datagram.size() > MEDIA_DATAGRAM_MAX_BYTES) return;
        std::copy(datagram.begin(), datagram.end(), buffers_[batched_].begin());
        commitCurrent(to, datagram.size(), castStatusLane);
    }

    void flush() noexcept;

  private:
    IMediaSocket& socket_;
    LaneCounters& counters_;
    std::array<std::array<uint8_t, MEDIA_DATAGRAM_MAX_BYTES>, BATCH> buffers_{};
    std::array<OutgoingDatagram, BATCH> batch_{};
    size_t batched_ = 0;
    bool stuck_ = false;
};

class CastRtpSender {
  public:
    using Clock = ScreenLane::Clock;
    struct Host {
        SenderBatch& batch;
        LaneCounters& counters;
        PictureLink::Wake changed;
        void* owner = nullptr;
        void (*serveOthers)(void* owner, const CastLane* flyingCast) noexcept = nullptr;
    };

    explicit CastRtpSender(const Host& host) noexcept : host_(host) {}

    void hearRtcp(CastLane& lane, const LaneInbound& in) noexcept;
    void turn(CastLane& lane) noexcept;
    void sendDtls(CastLane& lane) noexcept;
    void sendSound(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to) noexcept;

  private:
    static constexpr uint64_t CAST_SR_INTERVAL_US = 1'000'000;
    static constexpr uint64_t CAST_NACK_MIN_AGE_US = 250'000;
    static constexpr uint64_t CAST_NACK_MAX_AGE_US = 600'000;

    void obey(CastLane& lane, uint64_t nowUs) noexcept;
    void sendSr(CastLane& lane, net::SrtpSession& sealer, const MediaAddress& to,
                uint64_t nowUs) noexcept;
    void answerPicture(CastLane& lane, LanePicture& picture, net::SrtpSession& sealer,
                       const MediaAddress& to) noexcept;
    void continueFlight(CastLane& lane, LanePicture& picture, const MediaAddress& to) noexcept;
    void finishFlight(CastLane& lane, LanePicture& picture, uint32_t frame, uint32_t refFrame,
                      uint32_t totalPackets, uint32_t totalWireBytes, uint16_t lastTwcc,
                      uint32_t rtpTimestamp, uint64_t startUs, uint64_t captureUs,
                      uint64_t orderedUs, bool changed, uint64_t paceBps) noexcept;
    void sendFrame(CastLane& lane, LanePicture& picture, const PictureRing::Cell& cell,
                   net::SrtpSession& sealer, const MediaAddress& to) noexcept;
    void orderPicture(CastLane& lane, LanePicture& picture) noexcept;
    void refuse(CastLane& lane, LanePicture& picture, SendController::Refused why) noexcept;
    void leaveOut(CastLane& lane, LanePicture& picture) noexcept;
    void publishStatus(CastLane& lane) noexcept;

    Host host_;
};

} // namespace satellite::screen
