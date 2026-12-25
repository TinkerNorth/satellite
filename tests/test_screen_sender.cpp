// SPDX-License-Identifier: LGPL-3.0-or-later
// The send thread on a socket whose network the test holds: what it does while a
// flight has not left, while there is no room, in the middle of a flight, and with an
// encoder whose frames cannot be sent.
#include "adapters/screen/gf_kernel.h"
#include "adapters/screen/synthetic_picture.h"
#include "net/screen_lanes.h"
#include "net/udp_media_socket.h"
#include "screen_lane_viewer.h"
#include "test_util.h"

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
    HeldSocket(size_t capacity, bool counts) : capacity_(capacity), counts_(counts) {
        network_ = std::thread([this] { carry(); });
    }
    ~HeldSocket() override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        moved_.notify_all();
        network_.join();
    }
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

    std::atomic<uint32_t> sends{0};
    std::atomic<uint32_t> asked{0}; // for the unsent count, or for room
    std::atomic<size_t> bufferAsked{0};
    // Runs on the send thread after each run was taken, with its datagrams' sizes.
    std::function<void(const std::vector<size_t>&)> sent;

    bool open(uint16_t port, std::string& error) override { return real_.open(port, error); }
    uint16_t port() const noexcept override { return real_.port(); }
    void stopReceiving() override { real_.stopReceiving(); }
    void close() override { real_.close(); }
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
        return moved_.wait_for(lock, limit, [this] { return bytes_ + 1'500 <= capacity_; });
    }
    std::optional<size_t> unsentBytes() const noexcept override {
        const_cast<HeldSocket*>(this)->asked++;
        if (!counts_) return std::nullopt;
        return queued();
    }
    void setSendBuffer(size_t bytes) noexcept override { bufferAsked = bytes; }
    size_t sendBufferBytes() const noexcept override { return bufferAsked; }
    void setDestinations(std::span<const MediaAddress> /*to*/) override {}

  private:
    struct Waiting {
        MediaAddress to;
        Bytes bytes;
    };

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
        if (sent && !sizes.empty()) sent(sizes);
        return out;
    }

    void carry() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            moved_.wait(lock, [this] { return stopping_ || (!held_ && !queue_.empty()); });
            if (stopping_) return;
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
    bool counts_;
    mutable std::mutex mutex_;
    std::condition_variable moved_;
    std::deque<Waiting> queue_;
    size_t bytes_ = 0;
    bool held_ = false;
    bool stopping_ = false;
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

    explicit Stage(size_t capacity, bool counts = true) : socket(capacity, counts) {
        std::string error;
        EXPECT(lanes.start(0, error));
        offer.id = 5;
        randombytes_buf(offer.pairingKey.data(), offer.pairingKey.size());
        LaneSetup setup;
        setup.streamId = offer.id;
        setup.cipher = offer.cipher;
        setup.hostToClient = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::HostToClient, offer.id);
        setup.clientToHost = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::ClientToHost, offer.id);
        setup.viewer = loopback(viewerSocket.port());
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

void testFlightInTheSocket(bool counts) {
    TEST(counts ? "no frame is ordered while the system still holds the flight before"
                : "where the system keeps no count, a full socket is what says so");
    // Room for many flights with a count, and for one or two without: more when a slow
    // machine lowered the rate, so there the frames have to stop, whatever their number.
    Stage s(counts ? size_t{4} * 1024 * 1024 : size_t{64} * 1024, counts);
    s.show(s.picture, limitsFor(20'000'000));
    EXPECT(waitUntil([&] { return s.viewer->frames >= 30; }));
    s.socket.hold(true);
    EXPECT(waitUntil([&] { return s.socket.queued() > 0; }));
    const uint64_t atMost = s.framesSent() + 1;
    const auto turns = s.lanes.senderTurns();
    if (counts) {
        std::this_thread::sleep_for(300ms);
        EXPECT_TELLING(s.framesSent() <= atMost, s.framesSent()
                                                     << " sent, " << atMost << " at most");
    } else {
        uint64_t was = s.framesSent();
        auto since = SteadyClock::now();
        EXPECT(waitUntil([&] {
            const uint64_t is = s.framesSent();
            if (std::exchange(was, is) != is) since = SteadyClock::now();
            return SteadyClock::now() - since >= 300ms;
        }));
    }

    TEST("and meanwhile the thread neither blocks nor spins");
    EXPECT(waitUntil([&] { return s.lanes.senderTurns() > turns + 10; }));
    const CallsMade made(s.socket);
    std::this_thread::sleep_for(200ms);
    EXPECT_TELLING(made.areFew(), made);

    TEST("and goes on when there is room");
    const uint64_t sent = s.framesSent();
    s.socket.hold(false);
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
    TEST("the room asked for is about two flights at the present rate, and never too little");
    Stage s(size_t{4} * 1024 * 1024);
    EXPECT(waitUntil([&] { return s.socket.bufferAsked >= size_t{128} * 1024; }));
    s.show(s.picture, limitsFor(50'000'000));
    // 104,000 bytes a frame.
    EXPECT_TELLING(waitUntil([&] { return s.socket.bufferAsked >= 200'000; }),
                   s.socket.bufferAsked);
    EXPECT(s.socket.bufferAsked < 600'000);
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
    s.socket.sent = [&, waiting = false, large = 0U](const std::vector<size_t>& sizes) mutable {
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
    };
    s.show(s.picture, limitsFor(50'000'000));
    EXPECT(waitUntil([&] { return captured >= 50 && s.viewer->sounds >= 50; }));
    EXPECT_EQ(late.load(), 0U);
    TEST("something captured later than now is 0 old");
    EXPECT_EQ(s.viewer->oldestSoundUs.load(), 0U);
    s.picture.stop();
    s.lanes.stop();
    s.socket.sent = {};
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
    s.socket.sent = [&, before = uint64_t{0}](const std::vector<size_t>& sizes) mutable {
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
    };
    s.show(s.picture, limitsFor(50'000'000));
    EXPECT(waitUntil([&] { return batches >= 3; }));
    EXPECT_TELLING(most <= 16, most << " in one gap");
    EXPECT(waitUntil([&] { return s.viewer->frames >= 5; }));
    s.picture.stop();
    s.lanes.stop();
    s.socket.sent = {};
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

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_sender", [] {
        testFlightInTheSocket(true);
        testFlightInTheSocket(false);
        testNoRoom();
        testRoomFollowsTheRate();
        testSoundInsideAFlight();
        testInboundInsideAFlight();
        testUnusableEncoder();
        testEncoderThatLeavesFramesOut();
    });
}
