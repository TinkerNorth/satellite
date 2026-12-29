// SPDX-License-Identifier: LGPL-3.0-or-later

// A viewer on a real socket, and a relay between it and the host that loses,
// narrows and redirects what crosses. The viewer's rules are screen_viewer_model.h's.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/media_socket_port.h"
#include "net/media_crypto.h"
#include "net/net_compat.h"
#include "screen_viewer_model.h"
#include "test_util.h"
#include "core/sys/timed_wake.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <poll.h>
#endif

namespace satellite::screen::test {

using SteadyClock = std::chrono::steady_clock;

// The limit is for a machine that is slow, not for one that is not: a test that passes
// never waits for it.
inline bool waitUntil(const std::function<bool()>& holds,
                      std::chrono::milliseconds limit = std::chrono::seconds(20)) {
    const auto giveUpAt = SteadyClock::now() + limit;
    while (!holds()) {
        if (SteadyClock::now() >= giveUpAt) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Waits until a count has stood still for `quiet`.
inline bool settles(const std::atomic<uint32_t>& count, std::chrono::milliseconds quiet) {
    uint32_t was = count;
    auto since = SteadyClock::now();
    return waitUntil([&] {
        const uint32_t is = count;
        const auto now = SteadyClock::now();
        if (is != was) since = now;
        was = is;
        return now - since >= quiet;
    });
}

inline MediaAddress loopback(uint16_t port) { return {htonl(INADDR_LOOPBACK), port}; }

// A plain UDP socket on loopback, whose reads give up after a millisecond, or after
// whatever the system makes of that, which on Windows is longer. Nothing may count on
// it being soon.
class TestSocket {
  public:
    TestSocket() : socket_(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT(bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        socklen_t length = sizeof(address);
        getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
        const int room = 4 * 1024 * 1024;
        setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&room),
                   sizeof(room));
        netDisableUdpConnReset(socket_);
        netSetNonBlocking(socket_, true);
    }
    ~TestSocket() { closesocket(socket_); }
    TestSocket(const TestSocket&) = delete;
    TestSocket& operator=(const TestSocket&) = delete;

    uint16_t port() const { return port_; }
    void sendTo(uint16_t port, const Bytes& bytes) const {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(port);
        sendto(socket_, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()),
               0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }
    std::optional<Bytes> receive(int waitMs = 1) const {
#ifdef _WIN32
        WSAPOLLFD waited{socket_, POLLRDNORM, 0};
        if (WSAPoll(&waited, 1, waitMs) <= 0) return std::nullopt;
#else
        pollfd waited{socket_, POLLIN, 0};
        if (poll(&waited, 1, waitMs) <= 0) return std::nullopt;
#endif
        Bytes bytes(2048);
        const auto got = recvfrom(socket_, reinterpret_cast<char*>(bytes.data()),
                                  static_cast<int>(bytes.size()), 0, nullptr, nullptr);
        if (got < 0) return std::nullopt;
        bytes.resize(static_cast<size_t>(got));
        return bytes;
    }

  private:
    SOCKET socket_;
    uint16_t port_ = 0;
};

// The host sends to hostSide(); the viewer sends to viewerSide(). Down is host to
// viewer.
class LossyRelay {
  public:
    explicit LossyRelay(uint16_t hostPort) : hostPort_(hostPort) {
        down_ = std::thread([this] { carryDown(); });
        up_ = std::thread([this] { carryUp(); });
    }
    ~LossyRelay() {
        stopping_ = true;
        paceWait_.release();
        down_.join();
        up_.join();
    }
    LossyRelay(const LossyRelay&) = delete;
    LossyRelay& operator=(const LossyRelay&) = delete;

    uint16_t hostSide() const { return host_.port(); }
    uint16_t viewerSide() const { return viewer_.port(); }
    // The path's other address, as a phone's after it changed networks.
    uint16_t movedHostSide() const { return moved_.port(); }

    std::atomic<uint32_t> loseDownPercent{0};
    std::atomic<uint32_t> loseLargeDownOnce{0}; // so many full datagrams vanish, in a row
    std::atomic<uint64_t> bitsPerSecond{0};     // 0: as fast as it comes
    std::atomic<bool> cutUp{false};
    std::atomic<bool> cutDown{false};
    std::atomic<bool> sendFromMoved{false};
    std::atomic<uint32_t> arrivedAtMoved{0};
    std::atomic<uint32_t> arrivedAtHostSide{0};
    // Every datagram of the way up, as it was sent.
    std::vector<Bytes> sentUp() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return sentUp_;
    }

  private:
    struct Waiting {
        Bytes bytes;
        SteadyClock::duration txDur{0};
    };
    static constexpr auto LONGEST_QUEUE = std::chrono::milliseconds(60);

    void carryDown() {
        satellite::test::SplitMix64 random{0x10551};
        std::deque<Waiting> queue;
        SteadyClock::duration queuedDur{0};
        auto nextSendAt = SteadyClock::now();
        while (!stopping_) {
            for (const TestSocket* side : {&host_, &moved_}) {
                if (side == &moved_ && !sendFromMoved) continue;
                while (std::optional<Bytes> bytes = side->receive(queue.empty() ? 1 : 0)) {
                    (side == &moved_ ? arrivedAtMoved : arrivedAtHostSide)++;
                    if (cutDown || random() % 100 < loseDownPercent) continue;
                    if (bytes->size() > 1000 && loseLargeDownOnce > 0) {
                        loseLargeDownOnce--;
                        continue;
                    }
                    const uint64_t bps = bitsPerSecond.load(std::memory_order_relaxed);
                    const auto txDur =
                        bps != 0ULL
                            ? std::chrono::duration_cast<SteadyClock::duration>(
                                  std::chrono::nanoseconds(bytes->size() * 8'000'000'000ULL / bps))
                            : SteadyClock::duration::zero();
                    if (bps != 0ULL && queuedDur > LONGEST_QUEUE) continue;
                    if (queue.empty()) { nextSendAt = SteadyClock::now() + txDur; }
                    queuedDur += txDur;
                    queue.push_back({std::move(*bytes), txDur});
                    if (nextSendAt <= SteadyClock::now()) break;
                }
            }
            // True serial-wire shaping: transmit at most one rate-limited packet per serialization
            // interval so an OS scheduler stall on the relay thread never bursts a queued frame
            // back-to-back faster than `bitsPerSecond`.
            while (!queue.empty()) {
                const SteadyClock::duration frontDur = queue.front().txDur;
                const auto now = SteadyClock::now();
                if (frontDur > SteadyClock::duration::zero() && now < nextSendAt) break;
                if (viewerPort_ != 0) viewer_.sendTo(viewerPort_, queue.front().bytes);
                queuedDur =
                    queuedDur > frontDur ? queuedDur - frontDur : SteadyClock::duration::zero();
                queue.pop_front();
                if (frontDur > SteadyClock::duration::zero()) {
                    if (!queue.empty()) { nextSendAt = now + queue.front().txDur; }
                    break;
                }
            }
            if (!queue.empty() && !stopping_) {
                const auto left = nextSendAt - SteadyClock::now();
                if (left > SteadyClock::duration::zero()) {
                    paceWait_.acquireFor(
                        std::min(left, std::chrono::duration_cast<SteadyClock::duration>(
                                           std::chrono::microseconds(500))));
                }
            }
        }
    }

    void carryUp() {
        while (!stopping_) {
            std::optional<Bytes> bytes = viewer_.receive();
            if (!bytes) continue;
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                sentUp_.push_back(*bytes);
            }
            if (!cutUp) (sendFromMoved ? moved_ : host_).sendTo(hostPort_, *bytes);
        }
    }

  public:
    void setViewerPort(uint16_t port) { viewerPort_ = port; }

  private:
    uint16_t hostPort_;
    std::atomic<uint16_t> viewerPort_{0};
    TestSocket host_;
    TestSocket moved_;
    TestSocket viewer_;
    std::mutex mutex_;
    std::vector<Bytes> sentUp_;
    std::atomic<bool> stopping_{false};
    TimedSemaphore paceWait_;
    std::thread down_;
    std::thread up_;
};

struct StreamOffer {
    uint32_t id = 0;
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    MediaKeyBytes pairingKey{};
    StreamSalt salt{};
    ViewerSalt viewerSalt{};
    uint32_t reportEveryFrames = 1;
};

class LaneViewer {
  public:
    // `sentFrame` gives the bytes a frame must rebuild to.
    LaneViewer(const StreamOffer& offer, TestSocket& socket, uint16_t sendToPort,
               std::function<Bytes(const VideoHeader&)> sentFrame = {})
        : offer_(offer), socket_(socket), sendToPort_(sendToPort), model_(offer.reportEveryFrames),
          sealer_(offer.cipher,
                  deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                 MediaDirection::ClientToHost, offer.id),
                  offer.id),
          opener_(offer.cipher,
                  deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                 MediaDirection::HostToClient, offer.id),
                  offer.id) {
        model_.sentFrame = std::move(sentFrame);
        thread_ = std::thread([this] { run(); });
    }
    ~LaneViewer() { stop(); }
    LaneViewer(const LaneViewer&) = delete;
    LaneViewer& operator=(const LaneViewer&) = delete;

    void stop() {
        stopping_ = true;
        if (thread_.joinable()) thread_.join();
    }

    std::atomic<bool> quiet{false}; // sends nothing: a viewer that went away
    std::atomic<bool> neverReports{false};
    std::atomic<uint64_t> decodeTakesUs{3'000};
    std::atomic<uint32_t> holdsBack{0}; // pictures its decoder returns only as later ones come
    std::atomic<bool> neverDecodes{false};
    std::atomic<uint32_t> shown{0};   // the newest picture that left the decoder
    std::atomic<uint32_t> repeats{0}; // of the newest picture: small frames since a large one
    std::atomic<uint32_t> waiting{0}; // the most in the decoder as a picture left it,
                                      // since the test last wrote 0 here
    std::atomic<uint32_t> keyframesAsked{0}; // reports that asked for one
    std::atomic<uint32_t> smallest{UINT32_MAX};
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> newestFrame{0};
    std::atomic<uint32_t> wrongFrames{0};
    std::atomic<uint32_t> keyframes{0};
    std::atomic<uint32_t> repairShards{0};
    std::atomic<uint32_t> datagrams{0};
    std::atomic<uint32_t> idles{0};
    std::atomic<uint32_t> idleState{0};
    std::atomic<uint32_t> idleFrame{0};
    std::atomic<uint32_t> pongs{0};
    std::atomic<uint32_t> reports{0};
    std::atomic<uint32_t> sounds{0};
    std::atomic<uint32_t> soundGaps{0};
    std::atomic<uint32_t> oldestSoundUs{0}; // the largest captureAgeUs
    std::atomic<uint32_t> redundantSounds{0};
    std::atomic<uint32_t> endReason{0};
    std::atomic<uint32_t> ends{0};
    std::atomic<uint32_t> largest{0};
    std::atomic<uint32_t> refused{0};
    std::atomic<uint32_t> unsealed{0};
    std::atomic<uint32_t> repeatedNumbers{0};
    std::atomic<uint32_t> shortestPongWaitUs{UINT32_MAX}; // between the host's two times

    // The next datagram the viewer would send, for a test to send elsewhere.
    Bytes sealPing() {
        const std::lock_guard<std::mutex> lock(sealing_);
        std::array<uint8_t, 64> inner{};
        const size_t bytes = encodePing({++pingSeq_, 1}, inner);
        return sealed({inner.data(), bytes});
    }
    Bytes sealReport(const ReportMessage& report) {
        const std::lock_guard<std::mutex> lock(sealing_);
        std::array<uint8_t, REPORT_MAX_BYTES> inner{};
        const size_t bytes = encodeReport(report, inner);
        return sealed({inner.data(), bytes});
    }

  private:
    uint64_t nowUs() const {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - startedAt_)
                .count());
    }

    Bytes sealed(std::span<const uint8_t> inner) {
        Bytes datagram(inner.size() + MEDIA_OVERHEAD_BYTES);
        std::copy(inner.begin(), inner.end(), datagram.begin() + MEDIA_CLEAR_HEADER_BYTES);
        if (!sealer_.seal(datagram)) unsealed++;
        return datagram;
    }

    void send(std::span<const uint8_t> inner) {
        const std::lock_guard<std::mutex> lock(sealing_);
        const Bytes datagram = sealed(inner);
        if (!quiet) socket_.sendTo(sendToPort_, datagram);
    }

    void run() {
        uint64_t pingDueUs = 0;
        while (!stopping_) {
            model_.decodeUs = decodeTakesUs;
            model_.holdBack(holdsBack, true);
            model_.decodes = !neverDecodes;
            for (int i = 0; i < 64; i++) {
                std::optional<Bytes> datagram = socket_.receive();
                if (!datagram) break;
                take(*datagram);
                reportIfDue(); // not after the loop: at a full rate no read gives up
            }
            const uint64_t now = nowUs();
            if (now >= pingDueUs) {
                const Bytes ping = sealPing();
                if (!quiet) socket_.sendTo(sendToPort_, ping);
                pingDueUs = now + (datagrams == 0 ? 50'000U : 1'000'000U);
            }
            reportIfDue();
        }
    }

    void reportIfDue() {
        if (ends != 0) return;
        const auto report = model_.tick(nowUs());
        shown = model_.newestLeft();
        waiting = std::max<uint32_t>(waiting, std::exchange(model_.mostWaitingAsOneLeft, 0));
        if (report && !neverReports) {
            if (report->needKeyframe) keyframesAsked++;
            std::array<uint8_t, REPORT_MAX_BYTES> inner{};
            const size_t bytes = encodeReport(*report, inner);
            send({inner.data(), bytes});
            reports++;
        }
    }

    void take(Bytes& datagram) {
        const auto opened = opener_.open(datagram);
        if (!opened) {
            refused++;
            return;
        }
        if (!numbers_.insert(opened->packetNumber).second) repeatedNumbers++;
        datagrams++;
        largest = std::max<uint32_t>(largest, static_cast<uint32_t>(datagram.size()));
        smallest = std::min<uint32_t>(smallest, static_cast<uint32_t>(datagram.size()));
        const Bytes inner(opened->inner.begin(), opened->inner.end());
        model_.onDatagram(nowUs(), opened->packetNumber, inner);
        frames = static_cast<uint32_t>(model_.decodedCount());
        newestFrame = model_.newestDecoded();
        wrongFrames = model_.wrongFrames;
        repairShards = model_.repairShards;
        if (const auto video = decodeVideo(inner)) {
            if ((video->header.flags & VIDEO_FLAG_KEYFRAME) != 0 && video->header.shard == 0) {
                keyframes++;
            }
            if (video->header.shard == 0) {
                repeats = video->header.frameBytes < 2'000 ? repeats + 1 : 0;
            }
        } else if (const auto audio = decodeAudio(inner)) {
            if (soundSeq_ != 0 && audio->header.seq != soundSeq_ + 1) soundGaps++;
            soundSeq_ = audio->header.seq;
            oldestSoundUs = std::max(oldestSoundUs.load(), audio->header.captureAgeUs);
            sounds++;
            if (!audio->previous.empty()) redundantSounds++;
        } else if (const auto idle = decodeIdle(inner)) {
            idles++;
            idleState = idle->state;
            idleFrame = idle->newestFrame;
        } else if (const auto pong = decodePong(inner)) {
            pongs++;
            shortestPongWaitUs = std::min<uint32_t>(
                shortestPongWaitUs, static_cast<uint32_t>(pong->hostSendUs - pong->hostReceiveUs));
        } else if (const auto end = decodeEnd(inner)) {
            ends++;
            endReason = end->reason;
        } else if (const auto probe = decodeProbe(inner)) {
            std::array<uint8_t, PROBE_ACK_BYTES> ack{};
            const size_t bytes = encodeProbeAck(
                {probe->probeId, static_cast<uint16_t>(datagram.size()), probe->token}, ack);
            send({ack.data(), bytes});
        }
    }

    StreamOffer offer_;
    TestSocket& socket_;
    uint16_t sendToPort_;
    ViewerModel model_;
    std::mutex sealing_;
    MediaSealer sealer_;
    MediaOpener opener_;
    SteadyClock::time_point startedAt_ = SteadyClock::now();
    std::set<uint64_t> numbers_;
    uint32_t pingSeq_ = 0;
    uint32_t soundSeq_ = 0;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

} // namespace satellite::screen::test
