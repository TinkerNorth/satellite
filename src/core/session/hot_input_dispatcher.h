// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free, zero-allocation ThreadRole::Receive packet dispatcher for SessionService.
// Reads HotTable / RxEpoch directly without mutexes, routes gamepad/motion/battery/
// touchpad/pointer/keyboard/touch/pen/clipboard/session-mode/mic/heartbeat frames,
// and publishes RxPad diagnostics snapshots.
#pragma once

#include "core/hot_table.h"
#include "core/mic_worker.h"
#include "core/mpsc_queue.h"
#include "core/pointer_worker.h"
#include "core/ports.h"
#include "core/screen/screen_epoch.h"
#include "core/session/outbound_audio_router.h"
#include "core/types.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace satellite::session {

struct PendingClipboardEvent {
    uint32_t token = 0;
    ClipboardMessage msg{};
};

struct PendingSessionModeEvent {
    uint32_t token = 0;
    SessionModeMessage msg{};
};

class HotInputDispatcher {
  public:
    HotInputDispatcher(HotTable& hot, RxEpoch& rx, IGamepadPort& backend, IClientPort& client,
                       ILogPort& log, PointerWorker& pointer, MicWorker& mic,
                       OutboundAudioRouter& audio, std::atomic<int>& activePads) noexcept
        : hot_(hot), rx_(rx), backend_(backend), client_(client), log_(log), pointer_(pointer),
          mic_(mic), audio_(audio), activePads_(activePads) {}

    // ---- Lock-free hot UDP Receive handlers (0 locks, 0 steady-state allocs) ----
    bool getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                        bool* outSeenCounter = nullptr, int* outSlot = nullptr) const noexcept;

    void updatePostDecryptV4(uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder,
                             uint16_t clientPort, int slotHint = -1,
                             std::chrono::steady_clock::time_point now = {}) noexcept;

    bool handleGamepadData(uint32_t token, uint8_t ctrlIdx, const InputReport& input) noexcept;

    bool handleGamepadDataAndUpdate(uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder,
                                    uint16_t clientPort, uint8_t ctrlIdx, const InputReport& input,
                                    int slotHint = -1,
                                    std::chrono::steady_clock::time_point now = {}) noexcept;

    void answerHeartbeat(uint32_t token, const uint32_t* clientScreenEpoch,
                         const satellite::screen::ScreenEpoch* screenEpoch,
                         IScreenNoticePort* screenNotices);

    bool handleMotionData(uint32_t token, uint8_t ctrlIdx, const MotionReport& report);
    bool handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx, const BatteryReport& report);
    bool handleTouchpadData(uint32_t token, uint8_t ctrlIdx, const TouchpadReport& report,
                            bool mouseAllowed);
    bool handlePointerData(uint32_t token, const TouchpadReport& report, bool mouseAllowed);
    bool handleKeyboardData(uint32_t token, const KeyboardReport& report, bool keyboardAllowed);
    bool handleTextData(uint32_t token, const TextReport& report, bool keyboardAllowed);
    bool handlePointerAbsData(uint32_t token, const PointerAbsReport& report, bool mouseAllowed);
    bool handlePointerRelData(uint32_t token, const PointerRelReport& report, bool mouseAllowed);
    bool handleTouchData(uint32_t token, const TouchReport& report, bool mouseAllowed);
    bool handlePenData(uint32_t token, const PenReport& report, bool mouseAllowed);
    bool handleClipboardData(uint32_t token, const ClipboardMessage& msg, bool clipboardAllowed);
    bool handleSessionModeData(uint32_t token, const SessionModeMessage& msg);
    bool handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq, const uint8_t* opus,
                        size_t opusLen, bool micPolicyAllowed);

    // ---- Cold readers & deferred-callback drains ----
    uint64_t inputCountFor(uint32_t serial) const noexcept {
        return inputFrames_[serial & HOT_CTRL_SERIAL_MASK].load(std::memory_order_relaxed);
    }
    bool readRxPadForSnapshot(uint32_t serial, RxPadView& out) const noexcept;

    template <typename ClipFn, typename ModeFn>
    void drainDeferredEvents(ClipFn&& onClip, ModeFn&& onMode) {
        PendingClipboardEvent clipEv;
        while (pendingClipboard_->pop(clipEv)) { onClip(clipEv.token, clipEv.msg); }
        PendingSessionModeEvent modeEv;
        while (pendingSessionMode_.pop(modeEv)) { onMode(modeEv.token, modeEv.msg); }
    }

#ifdef SATELLITE_BUILD_TESTS
    void resetMicRateWindowForTest(uint32_t serial, uint32_t plugGen) noexcept;
    void bindReceiveThreadForTest() noexcept {
        rxOwnerForTest_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }
    uint64_t foreignRxWritesForTest() const noexcept {
        return foreignRxWrites_.load(std::memory_order_relaxed);
    }
#endif

  private:
    struct PadRead {
        int slot = -1;
        uint32_t keyEpoch = 0;
        uint32_t session = 0;
        bool active = false;
        uint32_t serial = 0;
        uint32_t info = 0;
        uint32_t gen = 0;
        uint32_t stamp = 0;
        uint32_t row = 0;
    };

    struct RxKeyboardState {
        uint32_t keyEpoch = 0;
        bool seenSeq = false;
        uint16_t maxSeq = 0;
        uint64_t seqMask = 0;
        bool seenTextSeq = false;
        uint16_t maxTextSeq = 0;
        bool seenAbsScrollSeq = false;
        uint16_t maxAbsScrollSeq = 0;
    };

    static void recordDatagram(HotSlot& slot, uint32_t keyEpoch, uint32_t counter,
                               uint64_t clientAddr,
                               std::chrono::steady_clock::time_point now) noexcept;
    void recordHotDatagram(uint32_t token, uint32_t counter, uint64_t clientAddr, int slotHint,
                           std::chrono::steady_clock::time_point now) noexcept;
    bool submitHotFrame(uint32_t token, uint8_t ctrlIdx, const InputReport& input, bool record,
                        uint32_t counter, uint64_t clientAddr, int slotHint,
                        std::chrono::steady_clock::time_point now) noexcept;

    bool readPad(uint32_t token, uint8_t ctrlIdx, PadRead& out) const noexcept;
    RxPad& rxPadFor(const PadRead& pad) noexcept;
    void noteRxWrite() noexcept;
    bool sessionName(int slot, uint32_t keyEpoch, std::string& out) const;
    bool dropMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint8_t cause);
    bool handOverMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint16_t seq, const uint8_t* opus,
                          size_t opusLen);

    HotTable& hot_;
    RxEpoch& rx_;
    IGamepadPort& backend_;
    IClientPort& client_;
    ILogPort& log_;
    PointerWorker& pointer_;
    MicWorker& mic_;
    OutboundAudioRouter& audio_;
    std::atomic<int>& activePads_;

    std::array<RxPad, MAX_BACKEND_CONTROLLERS + 1> rxPads_{};
    std::array<std::atomic<uint64_t>, HOT_CTRL_SERIAL_MASK + 1> inputFrames_{};
    std::array<RxSession, MAX_SESSIONS> rxSessions_{};
    std::array<RxKeyboardState, MAX_SESSIONS> rxKeyboard_{};

    using ClipboardQueue = satellite::MpscQueue<PendingClipboardEvent, 32>;
    std::unique_ptr<ClipboardQueue> pendingClipboard_{std::make_unique<ClipboardQueue>()};
    satellite::MpscQueue<PendingSessionModeEvent, 32> pendingSessionMode_;

#ifdef SATELLITE_BUILD_TESTS
    std::atomic<std::thread::id> rxOwnerForTest_{};
    std::atomic<uint64_t> foreignRxWrites_{0};
#endif
};

} // namespace satellite::session
