// SPDX-License-Identifier: LGPL-3.0-or-later

// One live Cast WebRTC media session sharing the media lane's UDP socket and hot threads.
// Ownership matches ScreenLane: RoleOwned members belong exclusively to ScreenSend or
// ScreenReceive, SPSC rings cross between two threads with zero locks, and SRTP session
// pointers are published off the hot threads and retired through PassCount.
#pragma once

#include "core/cast/cast_feedback.h"
#include "core/cast/ice_lite.h"
#include "core/cast/rtcp_wire.h"
#include "core/cast/rtp_packetizer.h"
#include "core/role_owned.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/media_socket_port.h"
#include "core/spsc_ring.h"
#include "net/screen_lane.h"
#include "net/srtp_session.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace satellite::screen {

struct DtlsDatagram {
    static constexpr size_t MAX_BYTES = 2048;
    std::array<uint8_t, MAX_BYTES> bytes{};
    uint16_t size = 0;
    std::span<const uint8_t> span() const noexcept { return {bytes.data(), size}; }
};
using DtlsRing = SpscRing<DtlsDatagram, 64>;

struct CastLaneSetup {
    uint64_t id = 1;
    std::string localUfrag;
    std::string localPwd;
    std::string remoteUfrag;
    uint8_t videoPt = 96;
    uint32_t videoSsrc = 0;
    std::string videoMid = "0";
    bool hasAudio = false;
    uint8_t audioPt = 111;
    uint32_t audioSsrc = 0;
    std::string audioMid = "1";
    uint32_t audioPtimeMs = 20;
    cast::RtpExtensionIds videoExtensions;
    cast::RtpExtensionIds audioExtensions;
    std::string cname = "satellite-cast";
    uint64_t ntpEpochAtStartUs = 0;
    bool sound = false;
    uint16_t videoStartSeq = 1;
    uint32_t videoStartTs = 0;
    uint16_t audioStartSeq = 1;
    uint32_t audioStartTs = 0;
};

struct CastMetricsAtomics {
    std::atomic<uint32_t> decodeUs{0};
    std::atomic<uint32_t> bufferUs{0};
    std::atomic<uint32_t> fpsMilli{0};
    std::atomic<uint64_t> framesDropped{0};
    std::atomic<uint32_t> generation{0};
};

// Owned exclusively by ScreenSend (via RoleOwned). Zero locks, zero allocations.
struct CastSendState {
    static constexpr size_t RETRANSMIT_RING = 512;

    struct RetransmitSlot {
        // Stores the already-protected SRTP packet so same-SSRC NACK retransmission
        // resends byte-identical ciphertext and AAD without reusing a GCM IV/nonce
        // (RFC 7714 §9.1).
        std::array<uint8_t, cast::RTP_MAX_PACKET_BYTES + net::SrtpSession::MAX_SRTP_OVERHEAD_BYTES>
            sealed{};
        uint16_t sealedLen = 0;
        uint16_t rtpSeq = 0;
        uint64_t sentAtUs = 0;
        bool valid = false;
        bool retransmitted = false;
    };

    explicit CastSendState(const CastLaneSetup& setup) noexcept
        : videoPkt({setup.videoPt, setup.videoSsrc, setup.videoExtensions, setup.videoMid,
                    cast::RTP_MAX_PACKET_BYTES, setup.videoStartSeq, setup.videoStartTs}),
          audioPkt({setup.audioPt, setup.audioSsrc, setup.audioExtensions, setup.audioMid,
                    setup.audioPtimeMs, setup.audioStartSeq, setup.audioStartTs}),
          feedback(setup.videoSsrc, 16'667), schedule(defaultCastLimits(), 0, {}) {}

    static SendLimits defaultCastLimits() noexcept {
        SendLimits limits;
        limits.bitrate = {16'667, 8'000'000, 1'000'000, 25'000'000};
        limits.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        limits.parityEnabled = false;
        return limits;
    }

    cast::H264RtpPacketizer videoPkt;
    cast::OpusRtpPacketizer audioPkt;
    cast::CastFeedbackAdapter feedback;
    FrameSchedule schedule;

    std::array<RetransmitSlot, RETRANSMIT_RING> retransmit{};
    std::array<uint8_t, cast::RTP_MAX_PACKET_BYTES> rtpScratch{};

    uint32_t pictureSerial = 0;
    uint32_t lastFrame = 0;
    uint32_t orderedFrame = 0;
    uint64_t orderedUs = 0;
    std::optional<uint64_t> askAgainUs;
    size_t flightBytes = 0;

    uint16_t twccSeq = 1;
    uint64_t lastSrUs = 0;
    uint64_t lastAudioSendUs = 0;
    bool hasAudioSent = false;
    bool mediaStarted = false;
    uint32_t lastMetricsGen = 0;
};

class CastLane {
  public:
    using Clock = ScreenLane::Clock;

    explicit CastLane(const CastLaneSetup& setup)
        : id(setup.id), startedAt(Clock::now()), ntpEpochAtStartUs(setup.ntpEpochAtStartUs),
          videoSsrc(setup.videoSsrc), audioSsrc(setup.audioSsrc), hasAudio(setup.hasAudio),
          audioPtimeMs(setup.audioPtimeMs), cname(setup.cname), soundOn(setup.sound),
          send(std::in_place, setup),
          ice(std::in_place, setup.localUfrag, setup.localPwd, setup.remoteUfrag) {}

    uint64_t clockUs(Clock::time_point at) const noexcept {
        const auto since = std::chrono::duration_cast<std::chrono::microseconds>(at - startedAt);
        return since.count() > 0 ? static_cast<uint64_t>(since.count()) : 0;
    }

    const uint64_t id;
    const Clock::time_point startedAt;
    const uint64_t ntpEpochAtStartUs;
    const uint32_t videoSsrc;
    const uint32_t audioSsrc;
    const bool hasAudio;
    const uint32_t audioPtimeMs;
    const std::string cname;

    std::atomic<MediaAddress> nominated{};
    std::atomic<uint64_t> lastStunUs{0};
    std::atomic<bool> soundOn;
    std::atomic<LanePicture*> picture{nullptr};
    std::atomic<net::SrtpSession*> srtpSealer{nullptr};
    std::atomic<net::SrtpSession*> srtcpOpener{nullptr};
    std::atomic<bool> lost{false};

    SoundRing sound;
    DtlsRing dtlsInbound;  // ScreenReceive -> ScreenWorker
    DtlsRing dtlsOutbound; // ScreenWorker -> ScreenSend
    LaneStatus status;
    CastMetricsAtomics metrics;

    RoleOwned<CastSendState, ThreadRole::ScreenSend> send;
    RoleOwned<cast::IceLite, ThreadRole::ScreenReceive> ice;
};

} // namespace satellite::screen
