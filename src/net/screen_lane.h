// SPDX-License-Identifier: LGPL-3.0-or-later

// One live stream as the lane's threads share it. Which thread owns what is in the
// types: a RoleOwned belongs to one thread, a ring has one thread on each side, and
// everything else is an atomic with one kind of writer.
#pragma once

#include "core/cast/rtcp_wire.h"
#include "core/cast/stun_wire.h"
#include "core/role_owned.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_link.h"
#include "core/screen/proven_address.h"
#include "core/screen/send_controller.h"
#include "core/screen/sent_frames.h"
#include "core/screen/stream_life.h"
#include "core/screen/stream_params.h"
#include "core/spsc_ring.h"
#include "net/media_crypto.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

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

// What the lane counts, for /api/debug. Relaxed: a reader wants totals.
struct LaneCounters {
    using Counter = std::atomic<uint64_t>;
    Counter framesSent{0};
    Counter keyframesSent{0};
    Counter bytesSent{0};
    Counter datagramsSent{0};
    Counter datagramsNotSent{0}; // refused by the system or out of room for too long
    Counter parityShardsSent{0};
    Counter repairShardsSent{0};
    Counter framesSkipped{0}; // encoded and not sent
    Counter soundPacketsSent{0};
    Counter reportsReceived{0};
    Counter datagramsReceived{0};
    Counter refusedMalformed{0};
    Counter refusedUnknownStream{0};
    Counter refusedReplay{0};
    Counter refusedTag{0};
    Counter refusedNoRoom{0};   // the sender was too far behind to be told
    Counter pingsUnanswered{0}; // over PongLimit
};
inline void count(LaneCounters::Counter& counter, uint64_t by = 1) noexcept {
    counter.fetch_add(by, std::memory_order_relaxed);
}

// How one stream does, written by the send thread and read by anyone.
struct LaneStatus {
    std::atomic<bool> opened{false};     // an address is proven
    std::atomic<MediaAddress> sendsTo{}; // that address; port 0 before
    std::atomic<uint64_t> bitsPerSecond{0};
    std::atomic<uint32_t> roundTripUs{0}; // 0: not measured
    std::atomic<uint32_t> lossPerMillion{0};
    std::atomic<bool> lossMeasured{false}; // by the reports of the last seconds
    std::atomic<uint64_t> framesSent{0};
    std::atomic<uint64_t> bytesSent{0};
    std::atomic<uint32_t> captureUs{0};        // host capture + GPU convert/wait (us)
    std::atomic<uint32_t> encodeUs{0};         // of the newest frame
    std::atomic<uint32_t> hostQueueUs{0};      // host pacing/ring wait before wire send (us)
    std::atomic<uint32_t> clientDecodeUs{0};   // from REPORT.decode10us * 10; 0 until reported
    std::atomic<uint32_t> clientPipelineUs{0}; // from REPORT.pipelineUs; 0 until reported
    std::atomic<bool> hdr10{false};
    std::atomic<uint32_t> orderedFps{0}; // the most ordered now; 0 without a picture
    SentFrames sentFrames;               // on the lane's clock
    std::atomic<bool> behind{false};     // ViewerPace::slowed
    // An EndReason once the last END left; the stream can be forgotten.
    std::atomic<uint8_t> closed{0};
};

static_assert(std::atomic<MediaAddress>::is_always_lock_free);

struct LaneSetup {
    uint32_t streamId = 0;
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    MediaKeyBytes hostToClient{};
    MediaKeyBytes clientToHost{};
    MediaAddress viewer; // where the PUT came from, and the port it named: not proven yet
    bool wireless = true;
    bool sound = false;
    SilenceLimits silence;
};

// A picture as the stream carries it: the link to the pipeline that makes it and
// what the controller may ask of it.
struct LanePicture {
    static constexpr uint64_t RATE_CAP_MASK = (uint64_t{1} << 56U) - 1ULL;
    static constexpr unsigned PACING_MODE_SHIFT = 56U;

    static constexpr uint64_t packRateTuning(uint64_t userCapBps, PacingMode mode) noexcept {
        return (userCapBps & RATE_CAP_MASK) |
               (static_cast<uint64_t>(static_cast<uint8_t>(mode)) << PACING_MODE_SHIFT);
    }

    static constexpr uint64_t unpackUserCapBps(uint64_t packed) noexcept {
        return packed & RATE_CAP_MASK;
    }

    static constexpr PacingMode unpackPacingMode(uint64_t packed) noexcept {
        switch (static_cast<uint8_t>(packed >> PACING_MODE_SHIFT)) {
        case static_cast<uint8_t>(PacingMode::LowestLatency):
            return PacingMode::LowestLatency;
        case static_cast<uint8_t>(PacingMode::Smooth):
            return PacingMode::Smooth;
        case static_cast<uint8_t>(PacingMode::Balanced):
        default:
            return PacingMode::Balanced;
        }
    }

    PictureLink link;
    SendLimits limits;
    uint32_t serial; // never the same for two pictures of a process
    // Lock-free Fast Path 1 live tuning (written by control thread, read on ScreenSend).
    // Single 64-bit word packs userCapBps [0..55] (0 = Auto) + PacingMode [56..63] so
    // ScreenSender::obey() never observes a transient torn (userCapBps, pacingMode) pair.
    std::atomic<uint64_t> rateTuningPacked{packRateTuning(0ULL, PacingMode::Balanced)};
    std::atomic<uint32_t> tuningGen{0};

    LanePicture(uint32_t maxFrameBytes, IPicturePort& port, const PictureLink::Wake& sender,
                const SendLimits& sendLimits, uint32_t number)
        : link(maxFrameBytes, port, sender), limits(sendLimits), serial(number),
          rateTuningPacked(packRateTuning(sendLimits.initialUserCapBps, sendLimits.pacingMode)) {}
};

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);

// At most so many PONGs in any second: a viewer asks for one a second, and whoever has
// its keys must not make the host send as fast as they do.
class PongLimit {
  public:
    static constexpr size_t IN_A_SECOND = 25;
    bool allows(uint64_t nowUs) noexcept {
        std::optional<uint64_t>& oldest = sentUs_[next_];
        if (oldest && nowUs - *oldest < 1'000'000) return false;
        oldest = nowUs;
        next_ = (next_ + 1) % IN_A_SECOND;
        return true;
    }

  private:
    std::array<std::optional<uint64_t>, IN_A_SECOND> sentUs_{};
    size_t next_ = 0;
};

// The send thread's half: everything a flight reads or numbers.
struct LaneSendState {
    explicit LaneSendState(const LaneSetup& setup)
        : sealer(setup.cipher, setup.hostToClient, setup.streamId),
          life(false, SOUND_ONLY_INTERVAL_US, setup.silence),
          schedule(soundOnlyLimits(setup.wireless), 0, {}), address(setup.viewer) {}

    // IDLE's first gap on a stream with no frames to space.
    static constexpr uint32_t SOUND_ONLY_INTERVAL_US = 100'000;
    static SendLimits soundOnlyLimits(bool wireless) {
        SendLimits limits;
        limits.bitrate = {SOUND_ONLY_INTERVAL_US, 1, 1, 1};
        limits.wireless = wireless;
        return limits;
    }

    // A long flight (> 32 datagrams) paced in bursts so a small switch buffer does not
    // overflow while other streams and sound are served between bursts.
    struct PacedFlight {
        ShardPlan plan;
        uint32_t parityShards = 0;
        uint8_t flags = 0;
        uint32_t nextShard = 0;
        uint64_t bytesSent = 0;
        uint64_t paceBps = 0;
        uint64_t startUs = 0;
        uint64_t orderedUs = 0;
        std::chrono::steady_clock::time_point startAt;
        std::chrono::steady_clock::time_point nextBurstAt;
        uint64_t lastPacketNumber = 0;
    };
    struct DeferredReport {
        ReportMessage report;
        uint64_t packetNumber = 0;
        std::chrono::steady_clock::time_point arrivedAt;
    };

    MediaSealer sealer;
    StreamLife life;
    FrameSchedule schedule;
    ProvenAddress address;
    ProbeTokens tokens;
    PongLimit pongs;
    std::optional<uint64_t> newestHeard; // packet number: orders the addresses
    std::optional<uint64_t> askAgainUs;  // when time alone may make a frame due
    std::optional<PacedFlight> pacedFlight;
    std::optional<DeferredReport> deferredReport;
    std::optional<RepairOrder> repair; // asked for while another flight was leaving
    uint32_t orderedFrame = 0;         // the order that stands, or was taken; 0: none
    uint64_t orderedUs = 0;            // and since when
    size_t flightBytes = 0;            // of a frame at the present rate
    uint64_t lastPacketNumber = 0;
    uint32_t pictureSerial = 0; // 0: none
    uint32_t tuningGen = 0;
    uint32_t lastFrame = 0;
    uint32_t soundSeq = 0;
    uint8_t previousSoundChannels = 0U;
    SoundPacket previousSound;
};

class ScreenLane {
  public:
    using Clock = std::chrono::steady_clock;

    explicit ScreenLane(const LaneSetup& setup)
        : streamId(setup.streamId), startedAt(Clock::now()), soundOn(setup.sound),
          send(std::in_place, setup),
          opener(std::in_place, setup.cipher, setup.clientToHost, setup.streamId) {}

    // The host's stream clock.
    uint64_t clockUs(Clock::time_point at) const noexcept {
        const auto since = std::chrono::duration_cast<std::chrono::microseconds>(at - startedAt);
        return since.count() > 0 ? static_cast<uint64_t>(since.count()) : 0;
    }
    // How old something captured then is. Never below 0: a capture clock can run ahead.
    uint32_t ageUs(Clock::time_point capturedAt, uint64_t nowUs) const noexcept {
        const uint64_t capturedUs = clockUs(capturedAt);
        if (capturedUs >= nowUs) return 0;
        return static_cast<uint32_t>(std::min<uint64_t>(nowUs - capturedUs, UINT32_MAX));
    }

    const uint32_t streamId;
    const Clock::time_point startedAt;

    // Control thread to send thread: the latest value is the one that counts.
    std::atomic<uint8_t> endReason{0}; // the first one stands
    std::atomic<LanePicture*> picture{nullptr};
    std::atomic<bool> soundOn;

    SoundRing sound;   // the sound feed's to fill, the send thread's to empty
    CursorRing cursor; // hardware cursor updates (MediaKind::Cursor 0x07), zero-lock
    LaneStatus status;

    RoleOwned<LaneSendState, ThreadRole::ScreenSend> send;
    RoleOwned<MediaOpener, ThreadRole::ScreenReceive> opener;
};

enum class LaneInboundKind : uint8_t { Native, CastStunReply, CastRtcp };

// What the receive thread hands the send thread: an authenticated native datagram,
// an authenticated Cast STUN reply to send, or a decrypted/parsed Cast compound RTCP packet.
struct LaneInbound {
    LaneInboundKind inboundKind = LaneInboundKind::Native;
    uint32_t streamId = 0;
    uint64_t castId = 0;
    MediaKind kind = MediaKind::Unknown;
    uint64_t packetNumber = 0;
    ScreenLane::Clock::time_point arrivedAt;
    MediaAddress from;
    size_t datagramBytes = 0;
    PingMessage ping;
    ProbeAckMessage probeAck;
    ReportMessage report;
    std::array<uint8_t, cast::STUN_RESPONSE_MAX_BYTES> stunReply{};
    size_t stunReplyBytes = 0;
    cast::RtcpInbound rtcp;
};
using LaneInboundRing = SpscRing<LaneInbound, 256>;

} // namespace satellite::screen
