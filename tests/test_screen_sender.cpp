// SPDX-License-Identifier: LGPL-3.0-or-later
// The send thread on a socket whose network the test holds: what it does while a
// flight has not left, while there is no room, in the middle of a flight, and with an
// encoder whose frames cannot be sent.
#include "core/screen/gf_kernel.h"
#include "adapters/screen/synthetic_picture.h"
#include "net/screen_lanes.h"
#include "net/udp_media_socket.h"
#include "screen_lane_viewer.h"
#include "test_util.h"
#include "core/sys/timed_wake.h"

#ifdef _WIN32
#include <mmsystem.h>
#endif

#include <sodium.h>

#include <condition_variable>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;

namespace {

// A real socket behind a queue of its own: the system's, with the network beyond it
// under the test's hand.
class HeldSocket final : public IMediaSocket {
  public:
    explicit HeldSocket(size_t capacity) : capacity_(capacity) {
        network_ = std::thread([this] { carry(); });
    }
    ~HeldSocket() override { stopNetwork(); }
    HeldSocket(const HeldSocket&) = delete;
    HeldSocket& operator=(const HeldSocket&) = delete;

    void hold(bool held) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            held_ = held;
        }
        moved_.notify_all();
    }
    size_t queued() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return bytes_;
    }
    void setSent(std::function<void(const std::vector<size_t>&)> callback) {
        const std::lock_guard<std::mutex> lock(sentMutex_);
        sent_ = std::move(callback);
    }

    void setDripDelayMs(uint32_t ms) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            dripDelayMs_ = ms;
        }
        if (ms == 0) dripWait_.release();
        moved_.notify_all();
    }

    std::atomic<uint32_t> sends{0};
    std::atomic<uint32_t> asked{0}; // for room
    std::atomic<size_t> bufferAsked{0};

    bool open(uint16_t port, std::string& error) override { return real_.open(port, error); }
    uint16_t port() const noexcept override { return real_.port(); }
    void stopReceiving() override { real_.stopReceiving(); }
    void close() override {
        stopNetwork();
        real_.close();
    }
    ReceiveOutcome receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept override {
        return real_.receive(into, out);
    }
    SendOutcome send(std::span<const OutgoingDatagram> run) noexcept override {
        try {
            return queue(run);
        } catch (...) { std::abort(); }
    }
    bool waitForRoom(std::chrono::microseconds limit) noexcept override {
        asked++;
        std::unique_lock<std::mutex> lock(mutex_);
        if (dripDelayMs_ > 0 && !held_ && !queue_.empty()) {
            const uint32_t drip = dripDelayMs_;
            const auto until = SteadyClock::now() + std::chrono::milliseconds(drip);
            lock.unlock();
            while (!stopping_.load(std::memory_order_relaxed)) {
                const auto left = until - SteadyClock::now();
                if (left <= SteadyClock::duration::zero()) break;
                dripWait_.acquireFor(left);
            }
            lock.lock();
            if (!stopping_.load(std::memory_order_relaxed) && !held_ && !queue_.empty()) {
                const Waiting next = std::move(queue_.front());
                queue_.pop_front();
                const std::array<OutgoingDatagram, 1> one{{{next.to, next.bytes}}};
                real_.send(one);
                bytes_ -= next.bytes.size();
                moved_.notify_all();
            }
            return bytes_ + 1'500 <= capacity_;
        }
        return moved_.wait_for(lock, limit, [this] { return bytes_ + 1'500 <= capacity_; });
    }
    void setSendBuffer(size_t bytes) noexcept override { bufferAsked = bytes; }
    size_t sendBufferBytes() const noexcept override { return bufferAsked; }
    void setDestinations(std::span<const MediaAddress> /*to*/) override {}

  private:
    struct Waiting {
        MediaAddress to;
        Bytes bytes;
    };

    void stopNetwork() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stopping_.store(true, std::memory_order_relaxed);
        }
        dripWait_.release();
        moved_.notify_all();
        if (network_.joinable()) network_.join();
    }

    SendOutcome queue(std::span<const OutgoingDatagram> run) {
        sends++;
        SendOutcome out;
        std::vector<size_t> sizes;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (const OutgoingDatagram& datagram : run) {
                if (bytes_ + datagram.bytes.size() > capacity_) {
                    out.full = true;
                    break;
                }
                queue_.push_back({datagram.to, {datagram.bytes.begin(), datagram.bytes.end()}});
                bytes_ += datagram.bytes.size();
                sizes.push_back(datagram.bytes.size());
                out.taken++;
            }
        }
        moved_.notify_all();
        if (!sizes.empty()) {
            const std::lock_guard<std::mutex> lock(sentMutex_);
            if (sent_) sent_(sizes);
        }
        return out;
    }

    void carry() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            moved_.wait(lock, [this] {
                return stopping_.load(std::memory_order_relaxed) ||
                       (!held_ && dripDelayMs_ == 0 && !queue_.empty());
            });
            if (stopping_.load(std::memory_order_relaxed)) return;
            const Waiting next = std::move(queue_.front());
            queue_.pop_front();
            const std::array<OutgoingDatagram, 1> one{{{next.to, next.bytes}}};
            real_.send(one);
            bytes_ -= next.bytes.size();
            moved_.notify_all();
        }
    }

    UdpMediaSocket real_;
    size_t capacity_;
    mutable std::mutex mutex_;
    std::mutex sentMutex_;
    std::function<void(const std::vector<size_t>&)> sent_;
    std::condition_variable moved_;
    TimedSemaphore dripWait_;
    std::deque<Waiting> queue_;
    size_t bytes_ = 0;
    uint32_t dripDelayMs_ = 0;
    bool held_ = false;
    std::atomic<bool> stopping_{false};
    std::thread network_;
};

// What the send thread asked of the socket since. It looks every 2 ms, with a datagram
// or two to send in between; one that spins makes hundreds in each.
class CallsMade {
  public:
    explicit CallsMade(const HeldSocket& socket) : socket_(socket), before_(total()) {}
    bool areFew() const { return calls() <= 2 * ms() + 50; }
    friend std::ostream& operator<<(std::ostream& out, const CallsMade& made) {
        return out << made.calls() << " calls in " << made.ms() << " ms";
    }

  private:
    uint32_t total() const { return socket_.sends + socket_.asked; }
    int64_t calls() const { return int64_t{total()} - before_; }
    int64_t ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - from_)
            .count();
    }

    const HeldSocket& socket_;
    SteadyClock::time_point from_ = SteadyClock::now();
    uint32_t before_;
};

SendLimits limitsFor(uint64_t bitsPerSecond, uint32_t maxFrameBytes = STREAM_MAX_FRAME_BYTES) {
    SendLimits limits;
    limits.bitrate = {16'666, bitsPerSecond, 1'000'000, 60'000'000};
    limits.maxFrameBytes = maxFrameBytes;
    limits.maxReferenceDistance = 4;
    limits.wireless = false;
    return limits;
}

struct Stage {
    HeldSocket socket;
    ScreenLanes lanes{socket, fastestGfKernel().multiplyAdd, {}};
    SyntheticPicture picture;
    TestSocket viewerSocket;
    StreamOffer offer;
    ScreenLane* lane = nullptr;
    std::unique_ptr<LaneViewer> viewer;

    explicit Stage(size_t capacity, SilenceLimits silence = {}) : socket(capacity) {
        std::string error;
        EXPECT(lanes.start(0, error));
        offer.id = nativeStreamId(5);
        randombytes_buf(offer.pairingKey.data(), offer.pairingKey.size());
        LaneSetup setup;
        setup.streamId = offer.id;
        setup.cipher = offer.cipher;
        setup.hostToClient = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::HostToClient, offer.id);
        setup.clientToHost = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::ClientToHost, offer.id);
        setup.viewer = loopback(viewerSocket.port());
        setup.silence = silence;
        lane = lanes.open(setup);
        EXPECT(lane != nullptr);
        viewer = std::make_unique<LaneViewer>(offer, viewerSocket, lanes.port());
    }
    ~Stage() {
        socket.hold(false);
        picture.stop();
        lanes.stop();
    }
    PictureLink* show(IPicturePort& port, const SendLimits& limits) {
        PictureLink* link = lanes.setPicture(offer.id, port, limits);
        EXPECT(link != nullptr);
        if (link != nullptr) {
            port.start(
                {{VideoCodec::H264, 1280, 720, 60}, limits.bitrate.startBps, limits.maxFrameBytes},
                *link);
        }
        return link;
    }
    uint64_t framesSent() const { return lane->status.framesSent; }
};

void testPathHeldDoesNotSpin() {
    TEST("when the viewer stops reporting, frames stop, the thread does not spin, and it resumes");
    Stage s(size_t{4} * 1024 * 1024);
    s.show(s.picture, limitsFor(20'000'000));
    EXPECT(waitUntil([&] { return s.viewer->frames >= 30; }));
    s.viewer->neverReports = true;
    uint64_t was = s.framesSent();
    auto since = SteadyClock::now();
    EXPECT(waitUntil([&] {
        const uint64_t is = s.framesSent();
        if (std::exchange(was, is) != is) since = SteadyClock::now();
        return SteadyClock::now() - since >= 300ms;
    }));
    const auto turns = s.lanes.senderTurns();
    const CallsMade made(s.socket);
    std::this_thread::sleep_for(200ms);
    EXPECT_TELLING(made.areFew(), made);
    EXPECT(s.lanes.senderTurns() >= turns);

    TEST("and goes on when reports return");
    const uint64_t sent = s.framesSent();
    s.viewer->neverReports = false;
    EXPECT(waitUntil([&] { return s.framesSent() >= sent + 30; }));
}

void testNoRoom() {
    TEST("a flight the socket has no room for is given up, not waited for");
    Stage s(size_t{9} * 1024);
    s.show(s.picture, limitsFor(2'000'000));
    EXPECT(waitUntil([&] { return s.viewer->frames >= 10; }));
    s.socket.hold(true);
    const uint64_t lost = s.lanes.counters().datagramsNotSent;
    const CallsMade made(s.socket);
    // PONGs, IDLEs and a flight fill it.
    EXPECT(waitUntil([&] {
        s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealPing());
        return s.lanes.counters().datagramsNotSent > lost;
    }));
    EXPECT_TELLING(made.areFew(), made);
    const auto turns = s.lanes.senderTurns();
    EXPECT(waitUntil([&] { return s.lanes.senderTurns() > turns + 4; }));
    const uint64_t sent = s.framesSent();
    s.socket.hold(false);
    EXPECT(waitUntil([&] { return s.framesSent() >= sent + 30; }));
}

void testRoomFollowsTheRate() {
    TEST("the room asked for respects the 2 MiB burst floor and grows cleanly for large flights");
    Stage s(size_t{8} * 1024 * 1024);
    EXPECT(waitUntil([&] { return s.socket.bufferAsked >= size_t{2} * 1024 * 1024; }));
    s.show(s.picture, limitsFor(50'000'000));
    // 50 Mbit/s stays on the 2 MiB burst floor (+25% headroom = 2.5 MiB).
    EXPECT_TELLING(waitUntil([&] { return s.socket.bufferAsked >= size_t{2} * 1024 * 1024; }),
                   s.socket.bufferAsked);
    EXPECT(s.socket.bufferAsked < size_t{4} * 1024 * 1024);
}

// The largest datagram that is neither a frame's nor a padded PROBE.
constexpr size_t SMALL = 600;

void testSoundInsideAFlight() {
    TEST("sound captured while a flight leaves goes after the batch, not after the flight");
    Stage s(size_t{8} * 1024 * 1024);
    s.lanes.setSound(s.offer.id, true);
    std::atomic<uint32_t> captured{0};
    std::atomic<uint32_t> late{0};
    std::atomic<uint32_t> between{0};
    // On the send thread, which is the only one that fills the ring here.
    s.socket.setSent([&, waiting = false, large = 0U](const std::vector<size_t>& sizes) mutable {
        for (const size_t bytes : sizes) {
            if (bytes > SMALL) {
                large++;
                continue;
            }
            if (!waiting) continue;
            if (large > 0) between++;
            if (large > 32) late++;
            waiting = false;
        }
        if (waiting || sizes.size() != 32 || sizes.back() <= SMALL) return;
        SoundPacket* packet = s.lane->sound.claim();
        if (packet == nullptr) return;
        packet->size = 100;
        packet->capturedAt = SteadyClock::now() + 1h; // a capture clock that runs ahead
        s.lane->sound.publish();
        captured++;
        waiting = true;
        large = 0;
    });
    s.show(s.picture, limitsFor(50'000'000));
    EXPECT(waitUntil([&] { return captured >= 50 && s.viewer->sounds >= 50; }));
    EXPECT_EQ(late.load(), 0U);
    TEST("something captured later than now is 0 old");
    EXPECT_EQ(s.viewer->oldestSoundUs.load(), 0U);
    s.picture.stop();
    s.lanes.stop();
    s.socket.setSent({});
}

void testInboundInsideAFlight() {
    TEST("a viewer that floods the host holds a flight up by 16 datagrams a batch, no more");
    Stage s(size_t{8} * 1024 * 1024);
    EXPECT(waitUntil([&] { return s.lane->status.opened.load(); }));
    const LaneCounters& counters = s.lanes.counters();
    const auto heard = [&] { return counters.pingsUnanswered.load(); };
    // Every PONG of this second is spent, so each PING heard is one counted.
    EXPECT(waitUntil([&] {
        s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealPing());
        return heard() > 0;
    }));
    std::atomic<uint32_t> batches{0};
    std::atomic<uint64_t> most{0};
    std::atomic<bool> full{false};
    s.socket.setSent([&, before = uint64_t{0}](const std::vector<size_t>& sizes) mutable {
        if (sizes.size() != 32 || sizes.back() <= SMALL) {
            before = heard();
            return;
        }
        if (!full) {
            // The ring fills while the thread is here.
            const uint64_t arrived = counters.datagramsReceived;
            for (int i = 0; i < 150; i++) {
                s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealPing());
            }
            waitUntil([&] { return counters.datagramsReceived >= arrived + 100; });
            full = true;
        } else if (batches < 3) {
            most = std::max<uint64_t>(most, heard() - before);
            batches++;
        }
        before = heard();
    });
    s.show(s.picture, limitsFor(50'000'000));
    EXPECT(waitUntil([&] { return batches >= 3; }));
    EXPECT_TELLING(most <= 16, most << " in one gap");
    EXPECT(waitUntil([&] { return s.viewer->frames >= 5; }));
    s.picture.stop();
    s.lanes.stop();
    s.socket.setSent({});
}

// An encoder whose output the test chooses.
class StubbornEncoder final : public IPicturePort {
  public:
    ~StubbornEncoder() override { StubbornEncoder::stop(); }
    PictureSupport support() override { return {}; }
    PictureStartResult start(const PictureStart&, IPictureSink& sink) override {
        stop();
        stopping_ = false;
        thread_ = std::thread([this, &sink] {
            while (!stopping_) {
                if (const auto order = sink.takeOrder(true)) {
                    {
                        const std::lock_guard<std::mutex> lock(mutex_);
                        orders_.push_back(*order);
                        times_.push_back(SteadyClock::now());
                    }
                    EncodedPicture out;
                    Bytes bytes(sizeFor(*order), 1);
                    out.annexB = bytes;
                    out.frame = order->frame;
                    out.refFrame = order->refFrame;
                    out.capturedAt = SteadyClock::now();
                    if (beforeDeliver) beforeDeliver(*order);
                    if (stopping_) break;
                    if (frameGap.count() > 0) std::this_thread::sleep_for(frameGap);
                    if (leavesOut && leavesOut(*order)) {
                        sink.onLeftOut();
                    } else {
                        sink.onPicture(out);
                    }
                }
                wake_.wait(SteadyClock::now() + 5ms);
            }
        });
        PictureStartResult out;
        out.started = true;
        return out;
    }
    void stop() override {
        stopping_ = true;
        wake_.notify();
        if (thread_.joinable()) thread_.join();
    }
    void setChangeCallback(std::function<void()> /*changed*/) override {}
    void orderChanged() noexcept override { wake_.notify(); }

    std::function<size_t(const PictureOrder&)> sizeFor;
    std::function<bool(const PictureOrder&)> leavesOut;
    std::function<void(const PictureOrder&)> beforeDeliver;
    std::chrono::milliseconds frameGap{0};
    std::vector<PictureOrder> orders() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return orders_;
    }
    std::vector<SteadyClock::time_point> times() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return times_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<PictureOrder> orders_;
    std::vector<SteadyClock::time_point> times_;
    std::atomic<bool> stopping_{false};
    satellite::TimedWake wake_;
    std::thread thread_;
};

void testUnusableEncoder() {
    for (const bool empty : {false, true}) {
        TEST(empty ? "an encoder that only gives nothing is found out"
                   : "an encoder that only gives too much is asked for less, then found out");
        StubbornEncoder encoder;
        Stage s(size_t{4} * 1024 * 1024);
        encoder.sizeFor = [empty](const PictureOrder& order) {
            return empty ? size_t{0} : size_t{order.maxBytes} + 1;
        };
        PictureLink* link = s.show(encoder, limitsFor(10'000'000, 50'000));
        if (link == nullptr) return;
        EXPECT(waitUntil([&] { return link->failure().has_value(); }));
        const auto failure = link->failure();
        EXPECT(failure && failure->unusable && failure->stage == PictureStage::Encode);
        const std::vector<PictureOrder> orders = encoder.orders();
        EXPECT_EQ(orders.size(), size_t{SendController::REFUSED_MAX});
        for (const PictureOrder& order : orders) {
            EXPECT(order.kind == PictureOrderKind::Keyframe);
            // What may be sent stays what it is; what is aimed at is what shrinks.
            EXPECT_EQ(order.maxBytes, 50'000U);
        }
        if (orders.size() < 2) return;
        // The path's size, probed meanwhile, moves the target by a header or two.
        EXPECT(empty ? orders.back().targetBytes > orders[0].targetBytes / 2
                     : orders[1].targetBytes <= orders[0].targetBytes / 2);
        // 1 + 2 + 4 + 8 + 15 + 15 + 15 frames' time.
        const auto times = encoder.times();
        EXPECT(times.back() - times.front() >= 900ms);
        EXPECT_EQ(s.framesSent(), 0U);
        encoder.stop();
    }

    TEST("one frame that was too large costs one keyframe and no more");
    StubbornEncoder encoder;
    Stage s(size_t{4} * 1024 * 1024);
    encoder.sizeFor = [refused = false](const PictureOrder& order) mutable {
        if (order.frame != 5 || std::exchange(refused, true)) return size_t{3'000};
        return size_t{order.maxBytes} + 1;
    };
    const PictureLink* link = s.show(encoder, limitsFor(10'000'000, 50'000));
    if (link == nullptr) return;
    EXPECT(waitUntil([&] { return s.viewer->frames >= 30; }));
    EXPECT(!link->failure());
    EXPECT_EQ(s.viewer->keyframes.load(), 2U);
    encoder.stop();
}

void testFlightBurstPacing() {
    TEST("flights of 32 datagrams or fewer, and any without a capacity sample, leave in one burst");
    {
        StubbornEncoder encoder;
        encoder.frameGap = 16ms;
        Stage s(size_t{8} * 1024 * 1024);
        // 30 data shards at the current shard limit -> <= 32 datagrams regardless of MTU.
        encoder.sizeFor = [](const PictureOrder&) { return size_t{25} * SHARD_LIMIT_START; };
        std::atomic<uint32_t> singleBatchFlights{0};
        std::atomic<uint32_t> splitFlights{0};
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            size_t large = 0;
            for (const size_t n : sizes) {
                if (n > 600) large++;
            }
            if (large >= 20 && large <= 32) {
                singleBatchFlights++;
            } else if (large >= 2 && large < 20) {
                splitFlights++;
            }
        });
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return singleBatchFlights >= 10; }));
        EXPECT_EQ(splitFlights.load(), 0U);
        encoder.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    TEST("a flight over 32 datagrams with no capacity sample leaves without waiting");
    {
        StubbornEncoder encoder;
        Stage s(size_t{8} * 1024 * 1024);
        // 96 datagrams (> 32), sent before any report provides a capacity sample.
        encoder.sizeFor = [](const PictureOrder& order) {
            return order.frame == 1 ? size_t{94} * SHARD_LIMIT_START : size_t{4'000};
        };
        std::atomic<uint32_t> largeSent{0};
        std::atomic<int64_t> firstLargeNs{0};
        std::atomic<int64_t> lastLargeNs{0};
        const auto origin = SteadyClock::now();
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            const auto ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - origin)
                    .count();
            for (const size_t n : sizes) {
                if (n <= 600) continue;
                const uint32_t count = largeSent.fetch_add(1) + 1;
                if (count == 1) firstLargeNs = ns;
                if (count <= 96) lastLargeNs = ns;
            }
        });
        s.viewer->neverReports = true; // no capacity sample ever arrives
        s.show(encoder, limitsFor(50'000'000));
        EXPECT(waitUntil([&] { return largeSent >= 96; }));
        // No pacing sleep: 96 datagrams leave immediately (< 50 ms even on a loaded machine).
        const int64_t spanMs = (lastLargeNs - firstLargeNs) / 1'000'000;
        EXPECT_TELLING(spanMs < 50, "unpaced 96-datagram span " << spanMs << " ms");
        encoder.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    TEST("a flight over 32 datagrams with a measured capacity paces datagrams 33+ in bursts "
         "and serves sound between them");
    {
        // Route through a 6 Mbit/s serial-wire relay so PathEstimator measures ~6 Mbit/s peak
        // capacity. Warmup frames (~18 KB -> ~26 ms wire time at 6 Mbit/s) are spaced at 35 ms so
        // the relay queue never overflows into drop-tail repairs, and remain long enough that even
        // a brief CI VM receive-thread stall cannot compress a frame span into >= 64 Mbit/s.
        HeldSocket socket(size_t{8} * 1024 * 1024);
        ScreenLanes lanes(socket, fastestGfKernel().multiplyAdd, {});
        std::string error;
        EXPECT(lanes.start(0, error));
        StreamOffer offer;
        offer.id = nativeStreamId(9);
        randombytes_buf(offer.pairingKey.data(), offer.pairingKey.size());
        LossyRelay relay(lanes.port());
        TestSocket viewerSock;
        relay.setViewerPort(viewerSock.port());
        relay.bitsPerSecond = 6'000'000;
        LaneSetup setup;
        setup.streamId = offer.id;
        setup.cipher = offer.cipher;
        setup.hostToClient = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::HostToClient, offer.id);
        setup.clientToHost = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::ClientToHost, offer.id);
        setup.viewer = loopback(relay.hostSide());
        ScreenLane* lane = lanes.open(setup);
        EXPECT(lane != nullptr);
        lanes.setSound(offer.id, true);
        LaneViewer viewer(offer, viewerSock, relay.viewerSide());

        StubbornEncoder encoder;
        encoder.frameGap = 35ms;
        std::atomic<bool> sendLong{false};
        std::atomic<uint32_t> longFrame{0};
        encoder.sizeFor = [&](const PictureOrder& order) {
            if (sendLong.exchange(false)) {
                longFrame = order.frame;
                return size_t{80} * SHARD_LIMIT_START; // > 64 datagrams even at 1472 B MTU
            }
            return size_t{16} * SHARD_LIMIT_START; // ~26 ms at 6 Mbit/s (>= 12 datagrams)
        };
        std::mutex timesMtx;
        std::vector<std::pair<SteadyClock::time_point, size_t>> bursts;
        std::atomic<bool> recording{false};
        std::atomic<bool> soundQueued{false};
        std::atomic<bool> soundBetween{false};
        socket.setSent([&](const std::vector<size_t>& sizes) {
            if (!recording) return;
            size_t large = 0;
            bool sawSmall = false;
            for (const size_t n : sizes) {
                if (n > 600) {
                    large++;
                } else {
                    sawSmall = true;
                }
            }
            if (sawSmall && soundQueued) soundBetween = true;
            if (large == 0) return;
            {
                const std::lock_guard<std::mutex> lock(timesMtx);
                bursts.emplace_back(SteadyClock::now(), large);
            }
            if (large == 32 && !soundQueued.exchange(true)) {
                if (SoundPacket* pkt = lane->sound.claim()) {
                    pkt->size = 100;
                    pkt->capturedAt = SteadyClock::now();
                    lane->sound.publish();
                }
            }
        });

        PictureLink* link = lanes.setPicture(offer.id, encoder, limitsFor(5'000'000));
        EXPECT(link != nullptr);
        encoder.start({{VideoCodec::H264, 1280, 720, 60}, 5'000'000, STREAM_MAX_FRAME_BYTES},
                      *link);
        // Wait until several warmup frames have been decoded AND reported back to ScreenSender
        // so PathEstimator has measured peak capacity before launching the 80-datagram flight.
        EXPECT(waitUntil(
            [&] { return viewer.frames >= 10 && lanes.counters().reportsReceived >= 3; }));
        recording = true;
        sendLong = true;
        EXPECT(waitUntil([&] {
            const std::lock_guard<std::mutex> lock(timesMtx);
            size_t total = 0;
            for (const auto& [t, c] : bursts) total += c;
            return longFrame != 0 && total >= 64;
        }));
        // Inspect the first burst of 32 and the paced bursts after it.
        std::vector<std::pair<SteadyClock::time_point, size_t>> recorded;
        {
            const std::lock_guard<std::mutex> lock(timesMtx);
            recorded = bursts;
        }
        size_t idx = 0;
        while (idx < recorded.size() && recorded[idx].second != 32) idx++;
        EXPECT(idx + 2 < recorded.size());
        if (idx + 2 < recorded.size()) {
            // Burst 1 = 32 datagrams (~47 KB) at 1.25 * 6 Mbit/s (~7.5 Mbit/s) -> ~50 ms to
            // burst 2.
            const auto gapMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   recorded[idx + 1].first - recorded[idx].first)
                                   .count();
            EXPECT_TELLING(gapMs >= 10, "paced burst gap "
                                            << gapMs << " ms (reports="
                                            << lanes.counters().reportsReceived.load()
                                            << ", burst2=" << recorded[idx + 1].second << ")");
            EXPECT_EQ(recorded[idx + 1].second, size_t{SendController::PACE_BURST_DATAGRAMS});
        }
        EXPECT(soundBetween.load());
        encoder.stop();
        lanes.stop();
        socket.setSent({});
    }
}

void testEncoderThatLeavesFramesOut() {
    TEST("an encoder that leaves every second frame out is asked again, and owes no keyframe");
    StubbornEncoder encoder;
    Stage s(size_t{4} * 1024 * 1024);
    encoder.sizeFor = [](const PictureOrder&) { return size_t{3'000}; };
    encoder.leavesOut = [last = uint32_t{0}](const PictureOrder& order) mutable {
        return std::exchange(last, order.frame) != order.frame;
    };
    const PictureLink* link = s.show(encoder, limitsFor(10'000'000, 50'000));
    if (link == nullptr) return;
    EXPECT(waitUntil([&] { return s.viewer->frames >= 30; }));
    EXPECT(!link->failure());
    EXPECT_EQ(s.viewer->keyframes.load(), 1U);
    encoder.stop();
}

void testSenderFlightAndSocketRules() {
    // Rule #3: a report for the stream whose flight is leaving waits until onFlightStarted.
    TEST("a report naming a frame still in flight waits until the flight finishes and repairs it");
    {
        Stage s(size_t{8} * 1024 * 1024);
        StubbornEncoder encoder;
        std::atomic<bool> sendBig{false};
        encoder.sizeFor = [&](const PictureOrder& order) {
            if (order.frame == 1) return size_t{3'000}; // < 8 shards: measures RTT, not capacity
            if (order.frame == 2) return size_t{64} * SHARD_LIMIT_PROBED;
            return size_t{3'000};
        };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame == 2) {
                waitUntil([&] { return sendBig.load(); });
            } else if (order.frame > 2) {
                std::this_thread::sleep_for(50ms);
            }
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return s.viewer->frames >= 1 && s.lane->status.roundTripUs > 0; }));
        s.viewer->neverReports = true;
        std::atomic<bool> injected{false};
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            if (injected || sizes.size() != 32 || sizes.back() <= SMALL) return;
            injected = true;
            ReportMessage report;
            report.ackFrame = 1;
            report.highestFrame = 2;
            report.gap = true;
            report.gapFrame = 2;
            report.neededCount = 1;
            report.needed[0] = 2;
            const uint64_t before = s.lanes.counters().datagramsReceived;
            s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealReport(report));
            waitUntil([&] { return s.lanes.counters().datagramsReceived > before; });
        });
        sendBig = true;
        EXPECT(waitUntil([&] { return injected.load(); }));
        EXPECT(waitUntil([&] { return s.lanes.counters().repairShardsSent >= 2; }));
        encoder.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    // Rules #4 and #27: another viewer's PING is answered inside a flight, and two GAP
    // reports for a second stream during the first stream's flight both produce repairs.
    TEST("inside one stream's flight, another stream's PING is answered and two GAPs both repair");
    {
        Stage s(size_t{8} * 1024 * 1024);
        TestSocket viewerSocketB;
        StreamOffer offerB;
        offerB.id = nativeStreamId(6);
        randombytes_buf(offerB.pairingKey.data(), offerB.pairingKey.size());
        LaneSetup setupB;
        setupB.streamId = offerB.id;
        setupB.cipher = offerB.cipher;
        setupB.hostToClient = deriveMediaKey(offerB.pairingKey, offerB.salt, offerB.viewerSalt,
                                             MediaDirection::HostToClient, offerB.id);
        setupB.clientToHost = deriveMediaKey(offerB.pairingKey, offerB.salt, offerB.viewerSalt,
                                             MediaDirection::ClientToHost, offerB.id);
        setupB.viewer = loopback(viewerSocketB.port());
        ScreenLane* laneB = s.lanes.open(setupB);
        EXPECT(laneB != nullptr);
        LaneViewer viewerB(offerB, viewerSocketB, s.lanes.port());

        StubbornEncoder encB;
        std::atomic<bool> stopB{false};
        encB.sizeFor = [](const PictureOrder&) { return size_t{3'000}; };
        encB.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame > 3) waitUntil([&] { return stopB.load(); });
        };
        PictureLink* linkB = s.lanes.setPicture(offerB.id, encB, limitsFor(20'000'000));
        EXPECT(linkB != nullptr);
        encB.start({{VideoCodec::H264, 1280, 720, 60}, 20'000'000, STREAM_MAX_FRAME_BYTES}, *linkB);
        EXPECT(waitUntil([&] {
            return viewerB.frames >= 3 && laneB->status.roundTripUs > 0 && s.lane->status.opened;
        }));
        viewerB.neverReports = true;
        viewerB.quiet = true;
        s.viewer->neverReports = true;
        const uint32_t pongsBefore = viewerB.pongs;

        StubbornEncoder encA;
        encA.sizeFor = [](const PictureOrder& order) {
            return order.frame == 1 ? size_t{128} * SHARD_LIMIT_START : size_t{3'000};
        };
        encA.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame > 1) std::this_thread::sleep_for(50ms);
        };
        std::atomic<bool> injected{false};
        std::atomic<bool> pongDuringFlight{false};
        std::atomic<uint32_t> largeSent{0};
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            for (const size_t n : sizes) {
                if (n > SMALL) {
                    largeSent++;
                } else if (injected && largeSent < 128) {
                    pongDuringFlight = true;
                }
            }
            if (injected || sizes.size() != 32 || sizes.back() <= SMALL) return;
            injected = true;
            // Send a PING + two GAP reports for stream B while stream A's 128-shard flight runs.
            ReportMessage gap2;
            gap2.ackFrame = 1;
            gap2.highestFrame = 3;
            gap2.gap = true;
            gap2.gapFrame = 2;
            gap2.neededCount = 1;
            gap2.needed[0] = 2;
            ReportMessage gap3 = gap2;
            gap3.gapFrame = 3;
            gap3.needed[0] = 3;
            const uint64_t before = s.lanes.counters().datagramsReceived;
            viewerSocketB.sendTo(s.lanes.port(), viewerB.sealPing());
            viewerSocketB.sendTo(s.lanes.port(), viewerB.sealReport(gap2));
            viewerSocketB.sendTo(s.lanes.port(), viewerB.sealReport(gap3));
            waitUntil([&] { return s.lanes.counters().datagramsReceived >= before + 3; });
        });
        s.show(encA, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return s.lanes.counters().repairShardsSent >= 5; }));
        EXPECT(waitUntil([&] { return viewerB.pongs > pongsBefore; }));
        EXPECT(pongDuringFlight.load());
        EXPECT_EQ(s.lanes.counters().repairShardsSent.load(), 5U);
        stopB = true;
        encA.stop();
        encB.stop();
        viewerB.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    // Rule #5: sound queued during a >32-shard parity run leaves after that batch, not at the end.
    TEST("sound is served between batches of a parity run over 32 shards");
    {
        Stage s(size_t{8} * 1024 * 1024);
        s.lanes.setSound(s.offer.id, true);
        StubbornEncoder encoder;
        std::atomic<bool> sendBig{false};
        encoder.sizeFor = [](const PictureOrder& order) {
            // Frame 1 is small (<8 shards) so no capacity sample -> unpaced.
            // Frame 2 is 128 data shards (4 batches of 32); maxLossRun=64 yields 64 parity shards
            // (2 batches of 32).
            return order.frame == 2 ? size_t{128} * SHARD_LIMIT_PROBED : size_t{3'000};
        };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame == 2) waitUntil([&] { return sendBig.load(); });
            if (order.frame > 2) std::this_thread::sleep_for(50ms);
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return s.viewer->frames >= 1 && s.lane->status.roundTripUs > 0; }));
        s.viewer->neverReports = true;
        // Inject a report with maxLossRun = 64 so frame 2 carries 64 parity shards.
        ReportMessage runReport;
        runReport.ackFrame = 1;
        runReport.highestFrame = 1;
        runReport.maxLossRun = 64;
        const uint64_t reportsBefore = s.lanes.counters().reportsReceived;
        s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealReport(runReport));
        EXPECT(waitUntil([&] { return s.lanes.counters().reportsReceived > reportsBefore; }));

        std::atomic<uint32_t> largeSent{0};
        std::atomic<bool> soundQueued{false};
        std::atomic<bool> soundSent{false};
        std::atomic<uint32_t> largeBeforeSound{0};
        std::atomic<uint32_t> largeAfterSound{0};
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            for (const size_t n : sizes) {
                if (n > SMALL) {
                    largeSent++;
                    if (soundQueued && !soundSent) largeBeforeSound++;
                    if (soundSent) largeAfterSound++;
                } else if (soundQueued && !soundSent) {
                    soundSent = true;
                }
            }
            // Batch 5 (shards 128..159) is the first batch of 32 parity shards.
            if (!soundQueued && largeSent >= 160 && sizes.size() == 32 && sizes.back() > SMALL) {
                if (SoundPacket* pkt = s.lane->sound.claim()) {
                    pkt->size = 100;
                    pkt->capturedAt = SteadyClock::now();
                    s.lane->sound.publish();
                    soundQueued = true;
                }
            }
        });
        sendBig = true;
        EXPECT(waitUntil([&] {
            return s.framesSent() >= 2 && soundSent.load() &&
                   largeBeforeSound + largeAfterSound >= 32;
        }));
        EXPECT_TELLING(largeBeforeSound == 0, largeBeforeSound << " parity shards beat sound");
        EXPECT_TELLING(largeAfterSound >= 32,
                       "only " << largeAfterSound << " parity shards followed sound");
        encoder.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    // Rule #6: sound queued during a >32-shard repair leaves after batch 1 of the repair.
    TEST("sound is served between batches of a repair over 32 shards");
    {
        Stage s(size_t{8} * 1024 * 1024);
        s.lanes.setSound(s.offer.id, true);
        StubbornEncoder encoder;
        encoder.sizeFor = [](const PictureOrder& order) {
            return order.frame == 2 ? size_t{100} * SHARD_LIMIT_PROBED : size_t{3'000};
        };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame > 2) std::this_thread::sleep_for(50ms);
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] {
            return s.framesSent() >= 2 && s.viewer->frames >= 1 && s.lane->status.roundTripUs > 0;
        }));
        s.viewer->neverReports = true;
        std::atomic<bool> soundQueued{false};
        std::atomic<bool> soundSent{false};
        std::atomic<uint32_t> largeBeforeSound{0};
        std::atomic<uint32_t> largeAfterSound{0};
        s.socket.setSent([&](const std::vector<size_t>& sizes) {
            for (const size_t n : sizes) {
                if (n > SMALL) {
                    if (soundQueued && !soundSent) largeBeforeSound++;
                    if (soundSent) largeAfterSound++;
                } else if (soundQueued && !soundSent) {
                    soundSent = true;
                }
            }
            if (!soundQueued && sizes.size() == 32 && sizes.back() > SMALL) {
                if (SoundPacket* pkt = s.lane->sound.claim()) {
                    pkt->size = 100;
                    pkt->capturedAt = SteadyClock::now();
                    s.lane->sound.publish();
                    soundQueued = true;
                }
            }
        });
        // Frame 2 is 100 data shards (1 block, up to 156 parity rows): ask for 60 repair shards.
        ReportMessage gap;
        gap.ackFrame = 1;
        gap.highestFrame = 2;
        gap.gap = true;
        gap.gapFrame = 2;
        gap.neededCount = 1;
        gap.needed[0] = 60;
        s.viewerSocket.sendTo(s.lanes.port(), s.viewer->sealReport(gap));
        EXPECT(waitUntil([&] {
            return s.lanes.counters().repairShardsSent >= 60 && soundSent.load() &&
                   largeBeforeSound + largeAfterSound >= 28;
        }));
        EXPECT_TELLING(largeBeforeSound == 0, largeBeforeSound << " repair shards beat sound");
        EXPECT_TELLING(largeAfterSound >= 20,
                       "only " << largeAfterSound << " repair shards followed sound");
        encoder.stop();
        s.lanes.stop();
        s.socket.setSent({});
    }

    // Rule #7: after one 10 ms wait in vain, the rest of a 200-datagram flight does not wait.
    TEST("a full socket costs one 10 ms wait for a 200-datagram flight, not one per batch");
    {
        Stage s(size_t{2} * 1024);
        EXPECT(waitUntil([&] { return s.lane->status.opened.load(); }));
        s.viewer->neverReports = true;
        s.socket.hold(true);
        const uint32_t askedBefore = s.socket.asked;
        const uint64_t notSentBefore = s.lanes.counters().datagramsNotSent;
        StubbornEncoder encoder;
        encoder.sizeFor = [](const PictureOrder& order) {
            return order.frame == 1 ? size_t{200} * SHARD_LIMIT_START : size_t{3'000};
        };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame > 1) std::this_thread::sleep_for(50ms);
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return s.framesSent() >= 1; }));
        const uint32_t askedDelta = s.socket.asked - askedBefore;
        const uint64_t dropped = s.lanes.counters().datagramsNotSent - notSentBefore;
        EXPECT_TELLING(dropped >= 190, "dropped " << dropped);
        // 200 datagrams is 7 batches: stuck_ means only batch 1 calls waitForRoom (1..2 calls,
        // not >= 7).
        EXPECT_TELLING(askedDelta <= 3, "waitForRoom called " << askedDelta << " times");
        encoder.stop();
        s.socket.hold(false);
        s.lanes.stop();
    }

    // Rule #8: each datagram taken resets the 10 ms NO_ROOM_LIMIT so a slow-draining flight
    // finishes without dropping.
    TEST("a socket that takes one datagram every 2 ms sends a 16-datagram flight without loss");
    {
        Stage s(size_t{1'600});
        EXPECT(waitUntil([&] { return s.lane->status.opened.load(); }));
        s.viewer->neverReports = true;
        s.socket.setDripDelayMs(2);
        const uint64_t notSentBefore = s.lanes.counters().datagramsNotSent;
        StubbornEncoder encoder;
        encoder.sizeFor = [](const PictureOrder& order) {
            return order.frame == 1 ? size_t{16} * SHARD_LIMIT_START : size_t{3'000};
        };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame > 1) std::this_thread::sleep_for(100ms);
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return s.framesSent() >= 1; }));
        EXPECT_EQ(s.lanes.counters().datagramsNotSent - notSentBefore, 0ULL);
        s.socket.setDripDelayMs(0);
        encoder.stop();
        s.lanes.stop();
    }

    // Rule #9: a picture delivered while the stream is paused is dropped and counts as skipped.
    TEST("a picture delivered after the stream paused is dropped, not sent");
    {
        Stage s(size_t{4} * 1024 * 1024, {150'000, 5'000'000});
        StubbornEncoder encoder;
        std::atomic<bool> tookSecond{false};
        std::atomic<bool> deliverSecond{false};
        encoder.sizeFor = [](const PictureOrder&) { return size_t{3'000}; };
        encoder.beforeDeliver = [&](const PictureOrder& order) {
            if (order.frame == 2) {
                tookSecond = true;
                waitUntil([&] { return deliverSecond.load(); });
            } else if (order.frame > 2) {
                std::this_thread::sleep_for(50ms);
            }
        };
        s.show(encoder, limitsFor(20'000'000));
        EXPECT(waitUntil([&] { return tookSecond.load() && s.framesSent() >= 1; }));
        s.viewer->quiet = true;
        // Wait past silence.pausesUs (150 ms) and one full sender pass so StreamLife is Paused.
        std::this_thread::sleep_for(220ms);
        const uint64_t turns = s.lanes.senderTurns();
        s.lanes.wakeSender();
        EXPECT(waitUntil([&] { return s.lanes.senderTurns() >= turns + 2; }));
        EXPECT_EQ(s.lane->status.closed.load(), 0U);
        const uint64_t sentBefore = s.framesSent();
        const uint64_t skippedBefore = s.lanes.counters().framesSkipped;
        deliverSecond = true;
        EXPECT(waitUntil([&] { return s.lanes.counters().framesSkipped > skippedBefore; }));
        EXPECT_EQ(s.framesSent(), sentBefore);
        encoder.stop();
        s.lanes.stop();
    }
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    const int rc = satellite::test::runMain("test_screen_sender", [] {
        testPathHeldDoesNotSpin();
        testFlightBurstPacing();
        testNoRoom();
        testRoomFollowsTheRate();
        testSoundInsideAFlight();
        testInboundInsideAFlight();
        testUnusableEncoder();
        testEncoderThatLeavesFramesOut();
        testSenderFlightAndSocketRules();
    });
#ifdef _WIN32
    timeEndPeriod(1);
#endif
    return rc;
}
