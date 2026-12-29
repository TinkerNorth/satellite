// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/receiver_control.h"

#include "net/receiver.h"

#include <condition_variable>
#include <mutex>
#include <semaphore>
#include <utility>

namespace {

ReceiveWake g_receiveWake;
std::atomic<bool> g_maintSleeping{false};
std::mutex g_rebindMtx;
std::condition_variable g_rebindCv;
std::mutex g_listenCbMtx;
std::function<void()> g_listeningStateCb;

std::counting_semaphore<>& maintWake() {
    static std::counting_semaphore<> sem{0};
    return sem;
}

} // namespace

namespace satellite::net::detail {

ReceiveWake& receiverWake() noexcept { return g_receiveWake; }

std::atomic<bool>& maintSleepingFlag() noexcept { return g_maintSleeping; }

void notifyListeningStateChanged() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(g_listenCbMtx);
        cb = g_listeningStateCb;
    }
    if (cb) { cb(); }
}

void waitRebindBackoff(std::chrono::milliseconds delay, const std::atomic<bool>& running) {
    std::unique_lock<std::mutex> lk(g_rebindMtx);
    g_rebindCv.wait_for(lk, delay, [&] { return !running.load(std::memory_order_seq_cst); });
}

void drainMaintWake() noexcept {
    while (maintWake().try_acquire()) {}
}

void waitMaintIdle(bool idle, std::chrono::milliseconds activeTick) {
    if (idle) {
        maintWake().acquire();
    } else {
        static_cast<void>(maintWake().try_acquire_for(activeTick));
    }
}

} // namespace satellite::net::detail

void wakeMaintenance() noexcept {
    if (g_maintSleeping.exchange(false, std::memory_order_seq_cst)) { maintWake().release(); }
}

void setListeningStateCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(g_listenCbMtx);
    g_listeningStateCb = std::move(cb);
}

void wakeReceiver() {
    { std::lock_guard<std::mutex> lk(g_rebindMtx); }
    g_rebindCv.notify_all();
    wakeMaintenance();
    g_receiveWake.wake();
}
