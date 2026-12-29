// SPDX-License-Identifier: LGPL-3.0-or-later

// The media lane in motion: one socket, a send thread, a receive thread and the
// fixed table of streams (plus an optional active Cast WebRTC lane) both read
// without a lock. One control thread at a time opens, changes and closes streams;
// docs/ARCHITECTURE.md, "Screen", says who owns each object.
#pragma once

#include "core/screen/gf256.h"
#include "core/screen/pass_count.h"
#include "net/cast_lane.h"
#include "net/screen_lane.h"
#include "core/sys/timed_wake.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen {

inline constexpr size_t MAX_LANES = 16;
inline constexpr size_t MAX_CAST_LANES = 4;

// PassCount is defined in core/screen/pass_count.h so platform capture hubs and
// fan-out adapters can synchronize quiescent reclamation without pulling net headers.

using LaneTable = std::array<std::atomic<ScreenLane*>, MAX_LANES>;
using CastLaneTable = std::array<std::atomic<CastLane*>, MAX_CAST_LANES>;

class ScreenLanes {
  public:
    // `changed` runs on the hot threads when a stream closed, sends to another
    // address, or has incoming Cast DTLS bytes: it only signals.
    ScreenLanes(IMediaSocket& socket, GfMultiplyAdd parityKernel, PictureLink::Wake changed);
    ~ScreenLanes();
    ScreenLanes(const ScreenLanes&) = delete;
    ScreenLanes& operator=(const ScreenLanes&) = delete;

    // Binds the port and starts both threads. False with a reason for the log.
    bool start(uint16_t port, std::string& error);
    // Joins both and closes the socket. The table stays as it is.
    void stop();
    // Drops every stream. Only with the threads stopped.
    void clear();
    bool running() const noexcept { return sender_.joinable(); }
    uint16_t port() const noexcept { return socket_.port(); }

    // The stream, valid until it is closed and forgotten; null when the table is full.
    ScreenLane* open(const LaneSetup& setup);
    ScreenLane* find(uint32_t streamId) const noexcept;
    // Starts END; the stream leaves the table when the last one was sent.
    void end(uint32_t streamId, EndReason reason) noexcept;
    void setSound(uint32_t streamId, bool on) noexcept;
    // Gives the stream a new picture, or none; the pipeline that filled the link
    // before was stopped. The old link stays until the send thread is done with it.
    PictureLink* setPicture(uint32_t streamId, IPicturePort& port, const SendLimits& limits);
    // Lock-free Fast Path 1 live bitrate cap (0 = Auto) and pacing mode update on the
    // active LanePicture without swapping pictureSerial or restarting capture/encode.
    bool setPictureRateTuning(uint32_t streamId, uint64_t userCapBps,
                              PacingMode pacingMode) noexcept;
    void clearPicture(uint32_t streamId);

    // ---- Cast WebRTC lanes sharing the same UDP port (up to MAX_CAST_LANES) ----
    CastLane* openCast(const CastLaneSetup& setup);
    CastLane* findCast(uint64_t id) const noexcept;
    CastLane* cast() const noexcept;
    bool hasCast() const noexcept { return liveCastCount() > 0; }
    size_t liveCastCount() const noexcept;
    void installCastSrtp(uint64_t id, std::unique_ptr<net::SrtpSession> sealer,
                         std::unique_ptr<net::SrtpSession> opener);
    void installCastSrtp(std::unique_ptr<net::SrtpSession> sealer,
                         std::unique_ptr<net::SrtpSession> opener);
    bool installCastSrtpKeys(uint64_t id, const SrtpKeyMaterial& keys);
    PictureLink* setCastPicture(uint64_t id, IPicturePort& port, const SendLimits& limits);
    PictureLink* setCastPicture(IPicturePort& port, const SendLimits& limits);
    void clearCastPicture(uint64_t id);
    void clearCastPicture();
    void setCastSound(uint64_t id, bool on) noexcept;
    void setCastSound(bool on) noexcept;
    void setCastRateTuning(uint64_t id, uint64_t userCapBps, PacingMode pacingMode) noexcept;
    void setCastRateTuning(uint64_t userCapBps, PacingMode pacingMode) noexcept;
    void updateCastMetrics(uint64_t id, uint32_t decodeUs, uint32_t bufferUs, uint32_t fpsMilli,
                           uint64_t framesDropped) noexcept;
    void updateCastMetrics(uint32_t decodeUs, uint32_t bufferUs, uint32_t fpsMilli,
                           uint64_t framesDropped) noexcept;
    void dropCast(uint64_t id);
    void dropCast();

    struct Closed {
        uint32_t streamId = 0;
        EndReason reason = EndReason::None;
    };
    // The streams that closed and were not forgotten yet.
    std::vector<Closed> closed() const;
    // The proven addresses of the streams in the table (including Cast nominated peer).
    std::vector<MediaAddress> destinations() const;
    // Takes a stream out of the table, closed or not. Whatever fills it, a picture
    // pipeline or a sound feed, was stopped before.
    void forget(uint32_t streamId);
    // Frees what no thread uses any more. Never waits.
    void reclaim();
    size_t retiredCount() const noexcept { return retired_.size(); }

    void wakeSender() noexcept { senderWake_.notify(); }
    PictureLink::Wake senderWake() noexcept;
    // Moves at least every half second while a stream is live.
    uint64_t senderTurns() const noexcept { return senderPass_.now(); }
    size_t liveCount() const noexcept;
    void forEach(const std::function<void(const ScreenLane&)>& look) const;
    const LaneCounters& counters() const noexcept { return counters_; }

  private:
    // Out of the table; freed once both threads have left the pass they were in.
    struct Retired {
        std::shared_ptr<void> what;
        uint64_t senderPass = 0;
        uint64_t receiverPass = 0;
    };
    void retire(std::shared_ptr<void> what);

    struct Owned {
        std::shared_ptr<ScreenLane> lane;
        std::shared_ptr<LanePicture> picture;
    };
    struct OwnedCast {
        std::shared_ptr<CastLane> lane;
        std::shared_ptr<LanePicture> picture;
        std::shared_ptr<net::SrtpSession> sealer;
        std::shared_ptr<net::SrtpSession> opener;
    };
    Owned* ownedOf(uint32_t streamId) noexcept;
    OwnedCast* ownedCastOf(uint64_t id) noexcept;
    OwnedCast* firstOwnedCast() noexcept;

    IMediaSocket& socket_;
    GfMultiplyAdd parityKernel_;
    PictureLink::Wake changed_;

    LaneTable table_{};
    CastLaneTable castTable_{};
    std::unique_ptr<LaneInboundRing> inbound_;
    LaneCounters counters_;
    TimedWake senderWake_;
    PassCount senderPass_;
    PassCount receiverPass_;
    std::atomic<bool> stopping_{false};

    // The control thread's own.
    std::array<Owned, MAX_LANES> owned_;
    std::array<OwnedCast, MAX_CAST_LANES> castOwned_;
    std::vector<Retired> retired_;
    uint32_t nextSerial_ = 1;

    std::thread sender_;
    std::thread receiver_;
};

} // namespace satellite::screen
