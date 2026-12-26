// SPDX-License-Identifier: LGPL-3.0-or-later
// One thread that waits for several sockets, for a time, or for another thread. A wait that
// should end and does not is stopped by the watch over every test.
#include "net/net_compat.h"
#include "net/socket_wait.h"
#include "test_util.h"

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace satellite::net;
using namespace std::chrono_literals;

namespace {

// Two UDP sockets on this PC, of which one speaks to the other.
struct Pair {
    SOCKET speaks = INVALID_SOCKET;
    SOCKET hears = INVALID_SOCKET;

    Pair() {
        hears = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        speaks = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(at);
        auto* const address = reinterpret_cast<sockaddr*>(&at);
        EXPECT(::bind(hears, address, sizeof(at)) == 0);
        EXPECT(::getsockname(hears, address, &size) == 0);
        EXPECT(::connect(speaks, address, sizeof(at)) == 0);
    }
    ~Pair() {
        closesocket(speaks);
        closesocket(hears);
    }
    Pair(const Pair&) = delete;
    Pair& operator=(const Pair&) = delete;

    void speak() const { EXPECT(::send(speaks, "x", 1, 0) == 1); }
    void hear() const {
        char byte = 0;
        EXPECT(::recv(hears, &byte, 1, 0) == 1);
    }
};

void aReadySocketEndsTheWait() {
    TEST("the wait ends when a socket is ready, and says which");
    SocketWait waits;
    const Pair one;
    const Pair two;
    std::array<SocketWatch, 2> watched = {SocketWatch{one.hears}, SocketWatch{two.hears}};
    two.speak();
    waits.wait(watched, std::nullopt);
    EXPECT(!watched[0].ready && watched[1].ready);

    // It is ready for as long as something is there to read.
    waits.wait(watched, std::nullopt);
    EXPECT(watched[1].ready);
    two.hear();
    one.speak();
    waits.wait(watched, std::nullopt);
    EXPECT(watched[0].ready && !watched[1].ready);
}

void roomToWriteCountsOnlyWhenAskedFor() {
    TEST("room to write ends the wait only for a socket that wants it");
    SocketWait waits;
    const Pair pair;
    std::array<SocketWatch, 1> watched = {SocketWatch{pair.speaks, true}};
    waits.wait(watched, std::nullopt);
    EXPECT(watched[0].ready);
    watched[0].writing = false;
    waits.wait(watched, SocketWait::Clock::now() + 20ms);
    EXPECT(!watched[0].ready);
}

void aTimeEndsTheWait() {
    TEST("the wait ends at its time, and one that has passed does not wait");
    SocketWait waits;
    const auto until = SocketWait::Clock::now() + 30ms;
    while (SocketWait::Clock::now() < until) waits.wait({}, until);
    waits.wait({}, SocketWait::Clock::now() - 1h);
    EXPECT(SocketWait::Clock::now() >= until);
}

void anotherThreadEndsTheWait() {
    TEST("another thread ends the wait, also when it says so before the wait begins");
    SocketWait waits;
    waits.wake();
    waits.wake();
    waits.wait({}, std::nullopt);

    // So often that some come in the very middle of a wait's end.
    constexpr int THREADS = 4;
    constexpr int TIMES = 20'000;
    std::atomic<int> said{0};
    std::vector<std::thread> others;
    others.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
        others.emplace_back([&] {
            for (int i = 0; i < TIMES; i++) {
                said.fetch_add(1, std::memory_order_release);
                waits.wake();
            }
        });
    }
    // Whatever is said last is always seen: no wake is lost between two waits.
    while (said.load(std::memory_order_acquire) < THREADS * TIMES) waits.wait({}, std::nullopt);
    for (std::thread& other : others) other.join();
    EXPECT_EQ(said.load(), THREADS * TIMES);
}

void aWakeEndsOneWaitOnly() {
    TEST("a wake that was heard does not end the next wait as well");
    SocketWait waits;
    for (int i = 0; i < 50; i++) waits.wake();
    waits.wait({}, std::nullopt);
    const auto until = SocketWait::Clock::now() + 30ms;
    int waited = 0;
    while (SocketWait::Clock::now() < until) {
        waits.wait({}, until);
        waited++;
    }
    EXPECT_TELLING(waited < 10, "it returned " << waited << " times");
}

void failedNonBlockingConnectEndsTheWait() {
    TEST("a refused non-blocking TCP connect ends an infinite wait instead of hanging");
    const SOCKET probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    EXPECT(probe != INVALID_SOCKET);
    if (probe == INVALID_SOCKET) return;
    sockaddr_in closed{};
    closed.sin_family = AF_INET;
    closed.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(closed);
    EXPECT(::bind(probe, reinterpret_cast<sockaddr*>(&closed), sizeof(closed)) == 0);
    EXPECT(::getsockname(probe, reinterpret_cast<sockaddr*>(&closed), &len) == 0);
    closesocket(probe);

    const SOCKET client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    EXPECT(client != INVALID_SOCKET);
    if (client == INVALID_SOCKET) return;
    EXPECT(netSetNonBlocking(client, true));
    const int rc = ::connect(client, reinterpret_cast<const sockaddr*>(&closed), sizeof(closed));
    if (rc != 0) {
        SocketWait waits;
        std::array<SocketWatch, 1> watched = {SocketWatch{client, true}};
        waits.wait(watched, std::nullopt);
        EXPECT(watched[0].ready);
    }
    closesocket(client);
}

} // namespace

int main() {
    return satellite::test::runMain("test_socket_wait", [] {
        EXPECT(netInit());
        aReadySocketEndsTheWait();
        roomToWriteCountsOnlyWhenAskedFor();
        aTimeEndsTheWait();
        anotherThreadEndsTheWait();
        aWakeEndsOneWaitOnly();
        failedNonBlockingConnectEndsTheWait();
    });
}
