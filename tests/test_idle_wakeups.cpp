// SPDX-License-Identifier: LGPL-3.0-or-later

// Daemon idle-wakeup discipline:
//   1. Maintenance thread sleeps at 0 Hz with zero active sessions, wakes
//      immediately when a session opens, returns to 0 Hz when all sessions
//      close, and stops promptly on shutdown.
//   2. Legacy discovery beacon blocks at 0 Hz when disabled, wakes immediately
//      on config toggle, and stops promptly on shutdown.
//   3. DatagramReceiver::wake() immediately unblocks a long (30 s) receive().
//   4. ReceiveWake::wake() immediately unblocks a blocking recvfrom() with no
//      SO_RCVTIMEO on POSIX (and on Windows).
//   5. The controller port is its own: nobody binds it beside us on any address, and
//      one that another program holds on one address is taken, said to be, and bound
//      once it is free.
//   6. The screen's two threads block with no stream, wake at once for one, block
//      again when it is gone, and stop promptly.
//   7. The thread that searches for TVs starts with the first question, and sleeps with
//      no end once nobody asks any more.
#include "adapters/client_adapter.h"
#include "app/app_state.h"
#include "core/wire_stats.h"
#include "core/config_store.h"
#include "core/ports.h"
#include "core/session_service.h"
#include "net/datagram_receiver.h"
#include "net/discovery.h"
#include "net/machine_id.h"
#include "net/net_compat.h"
#include "net/receive_wake.h"
#include "net/receiver.h"
#include "net/screen_lanes.h"
#include "net/udp_media_socket.h"

#include <sodium.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cast_loopback.h"
#include "test_util.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Minimal app-state globals required by net/receiver.cpp and net/discovery.cpp.
std::unique_ptr<ConfigStore> g_configStore;
std::atomic<bool> g_appRunning{true};
std::atomic<bool> g_listening{false};
std::atomic<uint16_t> g_listeningPort{0};
std::atomic<bool> g_mdnsResponderActive{false};
std::atomic<bool> g_uiAccess{false};
std::atomic<uint64_t> g_packetCount{0};
std::atomic<uint64_t> g_submitOk{0};
std::atomic<uint64_t> g_submitFail{0};
std::atomic<uint64_t> g_lastLoopUs{0};
std::atomic<uint64_t> g_maxLoopUs{0};
std::atomic<uint32_t> g_senderIP{0};
satellite::SeenDevices g_seenDevices;
std::atomic<uint64_t> g_decryptFail{0};
std::atomic<uint64_t> g_replayDrop{0};
std::string g_webDir;

namespace {

std::mutex g_logMtx;
std::vector<std::string> g_logs;

void clearLogs() {
    std::lock_guard<std::mutex> lk(g_logMtx);
    g_logs.clear();
}

bool logsContain(const std::string& needle) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    for (const std::string& line : g_logs) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

template <typename Pred> bool waitFor(Pred pred, std::chrono::milliseconds timeout = 1500ms) {
    const Clock::time_point deadline = Clock::now() + timeout;
    while (!pred()) {
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

class CountingGamepad final : public IGamepadPort {
  public:
    bool ensureBusOpen() override {
        busOpen_ = true;
        return true;
    }
    void closeBus() override { busOpen_ = false; }
    bool isBusOpen() const override { return busOpen_; }
    bool pluginDevice(uint32_t serial, GamepadIdentity) override {
        if (serial > 0 && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            plugged_[serial].store(true, std::memory_order_release);
            return true;
        }
        return false;
    }
    bool unplugDevice(uint32_t serial) override {
        if (serial > 0 && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            plugged_[serial].store(false, std::memory_order_release);
        }
        return true;
    }
    bool isDevicePlugged(uint32_t serial) const override {
        if (serial > 0 && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            return plugged_[serial].load(std::memory_order_acquire);
        }
        return false;
    }
    bool submitReport(uint32_t, const GamepadReport&) override { return true; }
    void setRumbleCallback(RumbleCallback) override {}
    bool submitMotion(uint32_t, const MotionReport&) override { return true; }
    bool submitBattery(uint32_t, const BatteryReport&) override { return true; }
    bool submitTouchpad(uint32_t, const TouchpadReport&) override { return true; }
    void refreshIdleInput() override { idleInputCalls.fetch_add(1, std::memory_order_relaxed); }
    void recheckDrivers() override { recheckCalls.fetch_add(1, std::memory_order_relaxed); }

    std::atomic<int> idleInputCalls{0};
    std::atomic<int> recheckCalls{0};

  private:
    bool busOpen_ = false;
    std::atomic<bool> plugged_[MAX_BACKEND_CONTROLLERS + 1]{};
};

class CaptureLog final : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        std::lock_guard<std::mutex> lk(g_logMtx);
        g_logs.push_back(msg);
    }
};

SOCKET bindLoopbackUdp(uint16_t& outPort) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    outPort = ntohs(bound.sin_port);
    return sock;
}

void testMaintenanceIdleSleepAndImmediateWake() {
    TEST("maintenance loop sleeps at 0 Hz with 0 sessions, wakes on session open, and exits fast");
    CountingGamepad gamepad;
    ClientAdapter client;
    CaptureLog log;
    SessionService svc(gamepad, client, log);
    svc.setSessionWakeCallback([] { wakeMaintenance(); });

    g_appRunning.store(true, std::memory_order_seq_cst);
    std::thread maint([&svc] { runMaintenanceLoopForTest(svc); });

    // With 0 sessions, maintenance must remain asleep for the whole 350 ms
    // window (previously spun at 10 Hz -> 3-4 ticks).
    std::this_thread::sleep_for(350ms);
    EXPECT_EQ(gamepad.idleInputCalls.load(), 0);
    EXPECT_EQ(gamepad.recheckCalls.load(), 0);

    // Opening a session must wake the maintenance thread promptly.
    std::vector<ControllerDescriptor> ctrls(1);
    ctrls[0].ctrlIdx = 0;
    ctrls[0].type = CONTROLLER_TYPE_XBOX;
    CryptoKey pairingKey{};
    pairingKey.fill(0x11);
    const SessionUpsertResult up =
        svc.upsertSession("dev-1", "Test Dish", "127.0.0.1", pairingKey, ctrls, false);
    EXPECT(!up.connectionId.empty());
    EXPECT(waitFor([&] { return gamepad.idleInputCalls.load() > 0; }, 1000ms));
    // The loop does this after that, so seeing the one says nothing of the other yet.
    EXPECT(waitFor([&] { return gamepad.recheckCalls.load() > 0; }, 1000ms));

    // Closing all sessions returns maintenance to 0 Hz sleep once the current
    // tick finishes.
    svc.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    std::this_thread::sleep_for(250ms);
    const int settledIdle = gamepad.idleInputCalls.load();
    const int settledRecheck = gamepad.recheckCalls.load();
    std::this_thread::sleep_for(350ms);
    EXPECT_EQ(gamepad.idleInputCalls.load(), settledIdle);
    EXPECT_EQ(gamepad.recheckCalls.load(), settledRecheck);

    // Shutdown must wake the sleeping thread immediately.
    const Clock::time_point t0 = Clock::now();
    g_appRunning.store(false, std::memory_order_seq_cst);
    wakeMaintenance();
    maint.join();
    EXPECT(Clock::now() - t0 < 500ms);

    // Regression: rapid start + immediate stop (racing drainMaintWake / maintSleepingFlag /
    // wakeMaintenance) must never lose a wake permit and deadlock in join().
    for (unsigned i = 0U; i < 64U; ++i) {
        g_appRunning.store(true, std::memory_order_seq_cst);
        std::thread quickMaint([&svc] { runMaintenanceLoopForTest(svc); });
        if ((i & 1U) != 0U) { std::this_thread::yield(); }
        g_appRunning.store(false, std::memory_order_seq_cst);
        wakeMaintenance();
        quickMaint.join();
    }
}

void testDiscoveryIdleAndToggleWake() {
    TEST("legacy discovery blocks at 0 Hz when disabled, wakes on toggle, and stops promptly");
    clearLogs();
    uint16_t dishPort = 0;
    const SOCKET dish = bindLoopbackUdp(dishPort);
    netSetRecvTimeoutMs(dish, 5000);
    Config initial;
    initial.discoveryBroadcastEnabled = false;
    initial.discPort = dishPort;
    g_configStore = std::make_unique<ConfigStore>(initial, nullptr);

    g_appRunning.store(true, std::memory_order_seq_cst);
    std::thread disc(discoveryThread, htonl(INADDR_LOOPBACK));

    std::this_thread::sleep_for(200ms);
    EXPECT(!logsContain("Legacy UDP broadcast beacon enabled"));

    g_configStore->update([](Config& c) {
        c.discoveryBroadcastEnabled = true;
        return true;
    });
    wakeDiscovery();
    EXPECT(waitFor([] { return logsContain("Legacy UDP broadcast beacon enabled"); }, 1000ms));
    std::string beacon(512, '\0');
    const auto heard = recv(dish, beacon.data(), static_cast<int>(beacon.size()), 0);
    EXPECT(heard > 0 && beacon.find(R"("service":"satellite")") != std::string::npos);
    closesocket(dish);

    g_configStore->update([](Config& c) {
        c.discoveryBroadcastEnabled = false;
        return true;
    });
    wakeDiscovery();
    EXPECT(waitFor([] { return logsContain("Legacy UDP broadcast beacon disabled"); }, 1000ms));

    const Clock::time_point t0 = Clock::now();
    g_appRunning.store(false, std::memory_order_seq_cst);
    wakeDiscovery();
    disc.join();
    EXPECT(Clock::now() - t0 < 500ms);
    g_configStore.reset();
}

void testDatagramReceiverWakeFromLongWait() {
    TEST("DatagramReceiver::wake immediately unblocks a 30 s receive()");
    uint16_t port = 0;
    SOCKET sock = bindLoopbackUdp(port);
    EXPECT(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) return;

    DatagramReceiver rx(sock, 512, 30000);
    std::atomic<int> rc{-99};
    const Clock::time_point t0 = Clock::now();
    std::thread reader([&] { rc.store(rx.receive(30000), std::memory_order_release); });

    std::this_thread::sleep_for(60ms);
    rx.wake();
    reader.join();

    EXPECT_EQ(rc.load(std::memory_order_acquire), -1);
    EXPECT(Clock::now() - t0 < 500ms);
    closesocket(sock);
}

void testReceiveWakeUnblocksBlockingRecvfrom() {
    TEST("ReceiveWake::wake immediately unblocks blocking recvfrom with no SO_RCVTIMEO");
    uint16_t port = 0;
    SOCKET sock = bindLoopbackUdp(port);
    EXPECT(sock != INVALID_SOCKET);
    if (sock == INVALID_SOCKET) return;

#ifndef _WIN32
    timeval tv{};
    socklen_t tvLen = sizeof(tv);
    EXPECT_EQ(getsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, &tvLen), 0);
    EXPECT_EQ(tv.tv_sec, 0);
    EXPECT_EQ(tv.tv_usec, 0);
#endif

    ReceiveWake wake;
    wake.arm(sock, port);

    std::atomic<int> bytes{-99};
    std::atomic<bool> done{false};
    std::thread reader([&] {
        uint8_t buf[64]{};
        sockaddr_in from{};
        socklen_t fromLen = sizeof(from);
        const int n = recvfrom(sock, reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        bytes.store(n, std::memory_order_release);
        wake.disarm();
        done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(60ms);
    const Clock::time_point wakeAt = Clock::now();
    wake.wake();
    const auto wakeTook = Clock::now() - wakeAt;
    if (!done.load(std::memory_order_acquire)) {
        // Guard against hanging forever if an external sandbox blocks loopback UDP.
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    reader.join();

    EXPECT(bytes.load(std::memory_order_acquire) >= 0);
    EXPECT(wakeTook < 500ms);
    if (sock != INVALID_SOCKET) closesocket(sock);
}

void testControllerPortAlone() {
    TEST("the controller port is its own: no other socket takes it, on any address");
    clearLogs();
    uint16_t taken = 0;
    const SOCKET squatter = bindLoopbackUdp(taken);
    uint16_t ours = 0;
    closesocket(bindLoopbackUdp(ours));
    Config config;
    config.udpPort = ours;
    g_configStore = std::make_unique<ConfigStore>(config, nullptr);
    CountingGamepad gamepad;
    ClientAdapter client;
    CaptureLog log;
    SessionService svc(gamepad, client, log);
    g_appRunning.store(true, std::memory_order_seq_cst);
    std::thread receiver([&] { receiverThread(svc, client); });
    EXPECT(waitFor([] { return g_listening.load(); }, 30s));
    const auto takes = [ours](uint32_t address, bool reuse) {
        const SOCKET other = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        const int on = reuse ? 1 : 0;
        setsockopt(other, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(address);
        to.sin_port = htons(ours);
        const bool bound = bind(other, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0;
        closesocket(other);
        return bound;
    };
    EXPECT_TELLING(!takes(INADDR_LOOPBACK, false), "port " << ours);
    EXPECT_TELLING(!takes(INADDR_ANY, false), "port " << ours);
#ifdef _WIN32
    // Where a socket that asks for reuse needs nobody's leave.
    EXPECT_TELLING(!takes(INADDR_LOOPBACK, true), "port " << ours);
    EXPECT_TELLING(!takes(INADDR_ANY, true), "port " << ours);
#endif

    const auto stop = [&receiver] {
        g_appRunning.store(false, std::memory_order_seq_cst);
        wakeReceiver();
        receiver.join();
    };
    stop();

    TEST("a port somebody holds on one address is taken, and said to be");
    const auto set = [](uint16_t port) {
        g_configStore->update([port](Config& c) {
            c.udpPort = port;
            return true;
        });
    };
    set(taken);
    g_appRunning.store(true, std::memory_order_seq_cst);
    receiver = std::thread([&] { receiverThread(svc, client); });
    const std::string said = "Failed to bind UDP port " + std::to_string(taken) + "; retrying";
    EXPECT_TELLING(waitFor([&] { return logsContain(said); }, 30s),
                   "listening " << g_listening.load() << " on " << taken);
    EXPECT(!g_listening);

    TEST("another port set meanwhile is bound without a restart");
    clearLogs();
    set(ours);
    EXPECT(waitFor([] { return g_listening.load(); }, 30s));
    EXPECT(logsContain("Listening on UDP port " + std::to_string(ours)));
    stop();
    set(taken);
    g_appRunning.store(true, std::memory_order_seq_cst);
    receiver = std::thread([&] { receiverThread(svc, client); });
    EXPECT(waitFor([&] { return logsContain(said); }, 30s));

    TEST("and it is bound once that program is gone");
    closesocket(squatter);
    EXPECT(waitFor([] { return g_listening.load(); }, 30s));
    EXPECT(logsContain("Listening on UDP port " + std::to_string(taken)));
    stop();
    g_configStore.reset();
}

void testScreenThreadsBlockWithNoStream() {
    TEST("the screen's threads block with no stream, wake at once for one, and stop promptly");
    using namespace satellite::screen;
    UdpMediaSocket socket;
    ScreenLanes lanes(socket, gfMultiplyAddScalar, {});
    std::string error;
    EXPECT(lanes.start(0, error));
    std::this_thread::sleep_for(100ms);
    uint64_t turns = lanes.senderTurns();
    std::this_thread::sleep_for(700ms);
    EXPECT_EQ(lanes.senderTurns(), turns);

    LaneSetup setup;
    setup.streamId = nativeStreamId(1);
    setup.viewer = {htonl(INADDR_LOOPBACK), 9};
    EXPECT(lanes.open(setup) != nullptr);
    EXPECT(waitFor([&] { return lanes.senderTurns() > turns; })); // it slept with no end
    // Two loops a pass: a stream nobody answers knocks every 50 ms and no more.
    turns = lanes.senderTurns();
    const Clock::time_point from = Clock::now();
    std::this_thread::sleep_for(500ms);
    const uint64_t turned = lanes.senderTurns() - turns;
    const auto knocks = static_cast<uint64_t>((Clock::now() - from) / 50ms) + 1;
    EXPECT_TELLING(turned <= 2 * knocks + 6, turned << " turns, " << knocks << " knocks");

    lanes.end(nativeStreamId(1), EndReason::Stopped);
    EXPECT(waitFor([&] { return !lanes.closed().empty(); }));
    lanes.forget(nativeStreamId(1));
    std::this_thread::sleep_for(100ms);
    turns = lanes.senderTurns();
    std::this_thread::sleep_for(700ms);
    EXPECT(lanes.senderTurns() - turns <= 2);
    const uint64_t settled = lanes.senderTurns();
    std::this_thread::sleep_for(700ms);
    EXPECT_EQ(lanes.senderTurns(), settled);

    const Clock::time_point t0 = Clock::now();
    lanes.stop();
    EXPECT(Clock::now() - t0 < 5s);
}

void testCastControlSleepsWhenNobodyAsks() {
    TEST("the search for TVs has no thread before the first question, and sleeps after the last");
    using namespace satellite::cast;
    using namespace satellite::cast::test;
    CastControl control(loopbackSetup({}, quietPort(), std::make_shared<RecordedMedia>()));
    control.setChangeCallback([] {});
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(control.turns(), uint64_t{0});

    control.search();
    EXPECT(waitFor([&] { return control.found().searching; }, 30s));
    EXPECT(waitFor([&] { return !control.found().searching; }, 30s));
    std::this_thread::sleep_for(100ms);
    const uint64_t turns = control.turns();
    std::this_thread::sleep_for(700ms);
    EXPECT_EQ(control.turns(), turns);

    control.search();
    EXPECT(waitFor([&] { return control.found().searching; }, 30s)); // it slept with no end
    const Clock::time_point t0 = Clock::now();
    control.close();
    EXPECT(Clock::now() - t0 < 5s);
}

} // namespace

void logMsg(LogLevel, const std::string&, const std::string& message) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    g_logs.push_back(message);
}

std::string ensureMachineId() { return "test-machine-id-0000"; }

int main() {
    return satellite::test::runMain("test_idle_wakeups", []() -> int {
        if (sodium_init() < 0) return 1;
        if (!netInit()) return 1;
        testMaintenanceIdleSleepAndImmediateWake();
        testDiscoveryIdleAndToggleWake();
        testDatagramReceiverWakeFromLongWait();
        testReceiveWakeUnblocksBlockingRecvfrom();
        testControllerPortAlone();
        testScreenThreadsBlockWithNoStream();
        testCastControlSleepsWhenNobodyAsks();
        netShutdown();
        return 0;
    });
}
