// SPDX-License-Identifier: LGPL-3.0-or-later

// One live stream as the lane's threads share it. Which thread owns what is in the
// types: a RoleOwned belongs to one thread, a ring has one thread on each side, and
// everything else is an atomic with one kind of writer.
#pragma once

#include "core/role_owned.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_link.h"
#include "core/screen/send_controller.h"
#include "core/screen/stream_life.h"
#include "core/screen/stream_params.h"
#include "core/spsc_ring.h"
#include "net/media_crypto.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace satellite::screen {

struct SoundPacket {
    static constexpr size_t MAX_BYTES = 400;
    std::array<uint8_t, MAX_BYTES> bytes{};
    uint16_t size = 0;
    std::chrono::steady_clock::time_point capturedAt;
    std::span<const uint8_t> packet() const noexcept { return {bytes.data(), size}; }
};
using SoundRing = SpscRing<SoundPacket, 64>;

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
    Counter refusedNoRoom{0}; // the sender was too far behind to be told
};
inline void count(LaneCounters::Counter& counter, uint64_t by = 1) noexcept {
    counter.fetch_add(by, std::memory_order_relaxed);
}

// How one stream does, written by the send thread and read by anyone.
struct LaneStatus {
    std::atomic<bool> opened{false}; // the viewer was heard
    std::atomic<uint64_t> bitsPerSecond{0};
    std::atomic<uint32_t> roundTripUs{0}; // 0: not measured
    std::atomic<uint32_t> lossPerMillion{0};
    std::atomic<uint64_t> framesSent{0};
    std::atomic<uint64_t> bytesSent{0};
    std::atomic<uint32_t> encodeUs{0}; // of the newest frame
    // An EndReason once the last END left; the stream can be forgotten.
    std::atomic<uint8_t> closed{0};
};

struct LaneSetup {
    uint32_t streamId = 0;
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    MediaKeyBytes hostToClient{};
    MediaKeyBytes clientToHost{};
    MediaAddress viewer; // where the PUT came from, and the port it named
    bool wireless = true;
    bool sound = false;
    SilenceLimits silence;
};

// A picture as the stream carries it: the link to the pipeline that makes it and
// what the controller may ask of it.
struct LanePicture {
    PictureLink link;
    SendLimits limits;
    uint32_t serial; // never the same for two pictures of a process

    LanePicture(uint32_t maxFrameBytes, IPicturePort& port, const PictureLink::Wake& sender,
                const SendLimits& sendLimits, uint32_t number)
        : link(maxFrameBytes, port, sender), limits(sendLimits), serial(number) {}
};

// The send thread's half: everything a flight reads or numbers.
struct LaneSendState {
    explicit LaneSendState(const LaneSetup& setup)
        : sealer(setup.cipher, setup.hostToClient, setup.streamId),
          life(false, SOUND_ONLY_INTERVAL_US, setup.silence),
          controller(soundOnlyLimits(setup.wireless)), viewer(setup.viewer),
          wireless(setup.wireless) {}

    // IDLE's first gap on a stream with no frames to space.
    static constexpr uint32_t SOUND_ONLY_INTERVAL_US = 100'000;
    static SendLimits soundOnlyLimits(bool wireless) {
        SendLimits limits;
        limits.bitrate = {SOUND_ONLY_INTERVAL_US, 1, 1, 1};
        limits.wireless = wireless;
        return limits;
    }

    MediaSealer sealer;
    StreamLife life;
    SendController controller;
    MediaAddress viewer;
    std::optional<uint64_t> newestHeard; // packet number: orders the addresses
    uint32_t pictureSerial = 0;          // 0: none
    uint32_t lastFrame = 0;
    uint32_t soundSeq = 0;
    SoundPacket previousSound;
    bool wireless;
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

    const uint32_t streamId;
    const Clock::time_point startedAt;

    // Control thread to send thread: the latest value is the one that counts.
    std::atomic<uint8_t> endReason{0}; // the first one stands
    std::atomic<LanePicture*> picture{nullptr};
    std::atomic<bool> soundOn;

    SoundRing sound; // the sound feed's to fill, the send thread's to empty
    LaneStatus status;

    RoleOwned<LaneSendState, ThreadRole::ScreenSend> send;
    RoleOwned<MediaOpener, ThreadRole::ScreenReceive> opener;
};

// What the receive thread hands the send thread: an authenticated datagram, read.
struct LaneInbound {
    uint32_t streamId = 0;
    MediaKind kind = MediaKind::Unknown;
    uint64_t packetNumber = 0;
    ScreenLane::Clock::time_point arrivedAt;
    MediaAddress from;
    PingMessage ping;
    ProbeAckMessage probeAck;
    ReportMessage report;
};
using LaneInboundRing = SpscRing<LaneInbound, 256>;

} // namespace satellite::screen
