// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/hot_table.h"
#include "core/mpsc_queue.h"
#include "core/ports.h"
#include "core/spsc_ring.h"
#include "core/worker_wake.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

inline constexpr size_t POINTER_FRAME_CAPACITY = 256;
inline constexpr size_t POINTER_COMMAND_CAPACITY = 256;

struct PointerFrame {
    enum class Kind : uint8_t {
        Touchpad,
        RawRel,
        AbsPointer,
        Keyboard,
        ReleaseAllKeys,
        Text,
        Touch,
        Pen,
    };
    Kind kind = Kind::Touchpad;
    uint32_t serial = 0;
    uint32_t stamp = 0;
    int slot = -1;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    bool sessionScoped = false;
    bool rawRelative = false;
    TouchpadReport report{};
    PointerRelReport rawRel{};
    PointerAbsReport abs{};
    KeyboardReport keyboard{};
    TextReport text{};
    TouchReport touch{};
    PenReport pen{};
};

struct PointerCommand {
    enum class Kind : uint8_t {
        Release,
        ReleaseSession,
        ReleaseAll,
        ReleaseAllKeys,
        Retry,
        BackdateRefusalLog,
        BackdateRefusalNotify,
    };
    Kind kind = Kind::Retry;
    uint32_t serial = 0;
    uint32_t stamp = 0;
    int slot = -1;
    uint32_t row = 0;
    int seconds = 0;
};

struct PointerMotion {
    int dx = 0;
    int dy = 0;
    int wheel = 0;
    int wheelH = 0;
    MouseButtons buttons;
    bool buttonsChanged = false;
};

PointerMotion touchpadPointerMotion(const TouchpadReport& prev, bool prevValid,
                                    const TouchpadReport& report, float& remX, float& remY);

class PointerWorker {
  public:
    using MouseAllowedFn = std::function<bool()>;

    PointerWorker(IGamepadPort& backend, ILogPort& log, HotTable& hot, RxEpoch* rx = nullptr,
                  IClientPort* client = nullptr, MouseAllowedFn mouseAllowed = {});
    ~PointerWorker();
    PointerWorker(const PointerWorker&) = delete;
    PointerWorker& operator=(const PointerWorker&) = delete;

    bool pushFrame(const PointerFrame& frame);
    void post(const PointerCommand& command);
    bool retryPending() const;
    PointerCounts counts() const;

#ifdef SATELLITE_BUILD_TESTS
    bool drainForTest();
    std::thread::id threadIdForTest() const;
#endif

  private:
    struct Pad {
        MouseButtons buttons;
        uint32_t releaseStamp = 0;
        uint32_t stamp = 0;
        TouchpadReport prev{};
        bool prevValid = false;
        float remX = 0.0f;
        float remY = 0.0f;
    };
    struct Session {
        uint32_t row = 0;
        uint32_t refusedRun = 0;
        bool refusalLogged = false;
        std::chrono::steady_clock::time_point refusalLoggedAt{};
        bool refusedNotified = false;
        std::chrono::steady_clock::time_point refusedNotifiedAt{};
        // Per-session 256-bit HID usage page 0x07 held-key bitset (P1-8).
        std::array<uint64_t, 4> heldKeys{};
        MouseButtons absButtons{};
        uint32_t lastDisplayKey = 0;
    };

    struct PendingSubmit {
        bool active = false;
        int dx = 0;
        int dy = 0;
        int wheel = 0;
        int wheelH = 0;
        int slot = -1;
        uint32_t row = 0;
        bool hadChange = false;
    };

    void run();
    bool hasWork() const;
    bool drainCommands();
    void process(const PointerFrame& frame, PendingSubmit& pending);
    void flushPending(PendingSubmit& pending);
    void apply(const PointerCommand& command);
    void releaseAllButtons();
    void releaseSessionKeys(int slot);
    void clearAllSessionKeys();
    bool anyOtherSessionHoldsKey(int skipSlot, uint16_t hidUsage) const noexcept;
    bool pointerArbitrationAllows(int slot, uint32_t row, uint32_t displayKey, bool hasButtonEdge);
    bool submit(int dx, int dy, int wheel, int wheelH = 0);
    void record(int slot, uint32_t row, bool ok);
    bool sendPointerRefused(int slot, uint32_t row, uint8_t state);
    Session& session(int slot, uint32_t row);
    bool deviceName(int slot, uint32_t row, std::string& out) const;

    IGamepadPort& backend_;
    ILogPort& log_;
    HotTable& hot_;
    RxEpoch* rx_ = nullptr;
    IClientPort* client_ = nullptr;
    MouseAllowedFn mouseAllowed_;
    using FrameRing = satellite::SpscRing<PointerFrame, POINTER_FRAME_CAPACITY>;
    using CommandQueue = satellite::MpscQueue<PointerCommand, POINTER_COMMAND_CAPACITY>;
    // Allocated once on cold construction to keep SessionService compact on 1 MB
    // Windows thread stacks while remaining strictly zero-alloc on the hot path.
    std::unique_ptr<FrameRing> frames_{std::make_unique<FrameRing>()};
    std::unique_ptr<CommandQueue> commands_{std::make_unique<CommandQueue>()};
    // Wait-free overflow flags so post() never spin-yields under service.state
    // even if the MPSC command ring is momentarily saturated.
    std::atomic<bool> overflowReleaseAll_{false};
    std::atomic<bool> overflowReleaseAllKeys_{false};
    std::atomic<bool> overflowRetry_{false};
    satellite::WorkerWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> retryPending_{false};
    std::atomic<uint64_t> injected_{0};
    std::atomic<uint64_t> refused_{0};
    std::atomic<uint64_t> framesDone_{0};
    std::atomic<uint64_t> commandsDone_{0};
    std::atomic<bool> lastFrameOk_{false};
#ifdef SATELLITE_BUILD_TESTS
    uint64_t framesAtLastDrain_ = 0;
#endif
    std::array<Pad, MAX_BACKEND_CONTROLLERS + 1> pads_{};
    std::array<Pad, MAX_SESSIONS> sessionPads_{};
    std::array<Session, MAX_SESSIONS> sessions_{};
    // 250 ms hysteresis pointer arbitration state (owned strictly by ThreadRole::Pointer).
    int pointerOwnerSlot_ = -1;
    uint32_t pointerOwnerRow_ = 0;
    uint32_t pointerOwnerDisplayKey_ = 0;
    std::chrono::steady_clock::time_point pointerOwnerLastAt_{};
    std::thread thread_;
};
