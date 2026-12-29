// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Cast media helpers:
//   * TV size/rate selection capped at 1920x1080 @ 60 fps H.264.
//   * Translating WebRTC RTCP (TWCC, RR, PLI, FIR) and receiver STREAM_STATS into the
//     same ReportMessage / FrameSchedule / SendController the media lane uses.
//   * 1 Hz still-frame keepalive so the Cast receiver never mistakes a still screen for
//     a stalled sender.
#pragma once

#include "core/cast/receiver_messages.h"
#include "core/cast/rtcp_wire.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/stream_params.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::cast {

inline constexpr uint32_t CAST_MAX_WIDTH = 1920;
inline constexpr uint32_t CAST_MAX_HEIGHT = 1080;
inline constexpr uint32_t CAST_MAX_FPS = 60;
// Send a repeat frame before the 1 s frameKeepalive promise expires.
inline constexpr uint64_t CAST_KEEPALIVE_US = 900'000;

// Picks an H.264 video format fitting both the Cast display and the host encoder,
// capped at 1920x1080 @ 60 fps. Returns nothing if the host cannot encode H.264.
std::optional<screen::VideoParams> pickCastVideo(std::optional<ReceiverStatus::Size> display,
                                                 const screen::HostScreen& host) noexcept;

// Snapshot of the receiver's STREAM_METRICS relevant to pacing a slow decoder.
struct ReceiverPaceReading {
    uint32_t decodeUs = 0; // 0 if unknown
    uint32_t bufferUs = 0; // jitter buffer delay in us
    uint32_t fpsMilli = 0; // decoded fps * 1000, 0 if unknown
    uint64_t framesDropped = 0;
    uint32_t generation = 0;
};

// Pure, zero-allocation adapter connecting one Cast viewer's sent RTP packets and
// received RTCP feedback to Satellite's single FrameSchedule / SendController.
class CastFeedbackAdapter {
  public:
    explicit CastFeedbackAdapter(uint32_t videoSsrc, uint32_t frameIntervalUs) noexcept
        : videoSsrc_(videoSsrc), frameIntervalUs_(std::max(frameIntervalUs, 1U)) {}

    // Record one RTP packet leaving on the wire (video or audio). Retransmits pass
    // `isRetransmit = true` so their delayed arrival does not stretch original flight span.
    void onPacketSent(uint16_t twccSeq, uint32_t frame, bool isVideo, uint32_t datagramBytes,
                      uint64_t sendUs, bool isRetransmit = false) noexcept;
    // Record that all RTP packets of `frame` have been sent.
    void onFrameFinished(uint32_t frame, uint32_t packetCount, uint16_t lastTwccSeq,
                         bool isKeyframe, uint64_t sendUs) noexcept;

    // Incorporate receiver STREAM_STATS pacing figures (decode time, jitter buffer delay,
    // decoded FPS, drops) so a slow receiver slows the ordered frame rate.
    void onReceiverMetrics(const ReceiverPaceReading& reading, uint32_t sentFps, uint64_t nowUs,
                           screen::FrameSchedule& schedule) noexcept;

    // Feed an incoming compound RTCP packet (TWCC, RR, PLI, FIR) into `schedule`.
    void onRtcp(const RtcpInbound& rtcp, uint64_t nowUs, uint64_t nowNtp,
                screen::FrameSchedule& schedule) noexcept;

    // Decide the next frame order, combining `FrameSchedule` with the 1 Hz still-frame
    // keepalive and ReportWatch (ordering nothing while sent packets go unacknowledged).
    screen::FrameSchedule::Due nextDue(screen::FrameSchedule& schedule, uint32_t datagramLimit,
                                       bool blocked, uint64_t nowUs) noexcept;

    // Update target frame interval across pictureSerial reconfigures WITHOUT wiping
    // twccClockShift_, rrBaselineRtt_, or sequence wrap state (WEB-CAST-02).
    void updateFrameInterval(uint32_t frameIntervalUs) noexcept {
        frameIntervalUs_ = std::max(frameIntervalUs, 1U);
        awaitingFeedback_ = false;
        pendingKeyframe_ = true;
    }

    bool awaitingFeedback() const noexcept { return awaitingFeedback_; }
    uint64_t lastFrameSentUs() const noexcept { return lastFrameSentUs_; }

  private:
    static constexpr size_t TWCC_RING = 1024;
    static constexpr size_t FRAME_RING = 64;

    struct SentPacket {
        uint32_t extTwccSeq = 0;
        uint32_t frame = 0;
        uint64_t sendUs = 0;
        uint32_t datagramBytes = 0;
        bool isVideo = false;
        bool valid = false;
    };

    struct FrameTrack {
        uint32_t frame = 0;
        uint32_t totalPackets = 0;
        uint32_t receivedPackets = 0;
        uint32_t maxExtTwccSeq = 0;
        int64_t firstArrivalUs = 0;
        int64_t lastArrivalUs = 0;
        bool hasArrival = false;
        bool timed = false;
    };

    uint32_t unwrapTxTwcc(uint16_t seq) noexcept;
    uint32_t unwrapRxTwcc(uint16_t seq) noexcept;

    uint32_t videoSsrc_;
    uint32_t frameIntervalUs_;
    std::array<SentPacket, TWCC_RING> packets_{};
    std::array<FrameTrack, FRAME_RING> frames_{};

    uint32_t txExtHigh_ = 0;
    bool txStarted_ = false;
    uint32_t rxExtHigh_ = 0;
    bool rxStarted_ = false;
    uint32_t rxTotalReceived_ = 0;
    uint64_t reportSeq_ = 0;

    uint32_t highestAckedFrame_ = 0;
    uint32_t highestSentFrame_ = 0;
    uint64_t lastFrameSentUs_ = 0;
    bool anyFrameSent_ = false;
    bool awaitingFeedback_ = false;

    bool hasFirSeq_ = false;
    uint8_t lastFirSeq_ = 0;
    bool pendingKeyframe_ = false;

    // Constant peer-TWCC-to-host clock shift and RR baseline so RR and TWCC
    // feed PathWait in one wrap-safe clock domain with zero domain jumps.
    std::optional<uint32_t> twccClockShift_;
    std::optional<uint32_t> rrBaselineRtt_;
    bool twccCameFirst_ = false;

    // Receiver-reported decoder pace state (from STREAM_METRICS).
    bool draining_ = false;
    uint64_t drainUntilUs_ = 0;
    uint16_t decoderDecode10us_ = 0;
    uint64_t lastDroppedFrames_ = 0;
    uint32_t lastMetricsGen_ = 0;
};

} // namespace satellite::cast
