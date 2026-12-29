// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/session/hot_input_dispatcher.h"

#include <cstring>

namespace satellite::session {

namespace {

constexpr int RX_READ_ATTEMPTS = 64;

void publishRxMotion(RxPad& rx, const MotionReport& report, bool delivered) noexcept {
    rx.ownFlags |= RX_PAD_MOTION;
    rx.ownFlags =
        delivered ? (rx.ownFlags | RX_PAD_MOTION_SINK) : (rx.ownFlags & ~RX_PAD_MOTION_SINK);
    rx.beginWrite();
    storeWords(rx.motion, report);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

void publishRxBattery(RxPad& rx, const BatteryReport& report) noexcept {
    rx.ownFlags |= RX_PAD_BATTERY;
    rx.beginWrite();
    rx.battery.store(static_cast<uint32_t>(report.level) |
                         (static_cast<uint32_t>(report.status) << 8U),
                     std::memory_order_relaxed);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

void publishRxTouchpad(RxPad& rx, const TouchpadReport& report, uint8_t mode,
                       uint32_t keyEpoch) noexcept {
    rx.ownFlags |= RX_PAD_TOUCHPAD;
    rx.beginWrite();
    storeWords(rx.touchpad, report);
    rx.touchpadMode.store(mode, std::memory_order_relaxed);
    rx.touchpadKeyEpoch.store(keyEpoch, std::memory_order_relaxed);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

} // namespace

void HotInputDispatcher::recordDatagram(HotSlot& slot, uint32_t keyEpoch, uint32_t counter,
                                        uint64_t clientAddr,
                                        std::chrono::steady_clock::time_point now) noexcept {
    if (slot.clientAddr.load(std::memory_order_relaxed) != clientAddr) {
        slot.clientAddr.store(clientAddr, std::memory_order_release);
    }
    slot.lastCounter.store(counter, std::memory_order_relaxed);
    const auto ts = now.time_since_epoch().count() != 0 ? now : std::chrono::steady_clock::now();
    slot.lastPacketTicks.store(hotTicks(ts), std::memory_order_relaxed);
    if (slot.replayKeyEpoch.load(std::memory_order_relaxed) == keyEpoch) return;
    slot.replayKeyEpoch.store(keyEpoch, std::memory_order_release);
    slot.feedbackPending.store(true, std::memory_order_release);
}

bool HotInputDispatcher::getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                                        bool* outSeenCounter, int* outSlot) const noexcept {
    const int index = hot_.find(token);
    if (index < 0) return false;
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        slot.loadKey(outKey.data());
    });
    if (!stable || slotToken != token) return false;
    const bool seen = slot.replayKeyEpoch.load(std::memory_order_relaxed) == keyEpoch;
    outLastCounter = seen ? slot.lastCounter.load(std::memory_order_relaxed) : 0;
    if (outSeenCounter != nullptr) *outSeenCounter = seen;
    if (outSlot != nullptr) *outSlot = index;
    return true;
}

void HotInputDispatcher::recordHotDatagram(uint32_t token, uint32_t counter, uint64_t clientAddr,
                                           int slotHint,
                                           std::chrono::steady_clock::time_point now) noexcept {
    const int index =
        (slotHint >= 0 && slotHint < static_cast<int>(MAX_SESSIONS) &&
         hot_.tokens[static_cast<size_t>(slotHint)].load(std::memory_order_relaxed) == token)
            ? slotHint
            : hot_.find(token);
    if (index < 0) return;
    HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
    });
    if (stable && slotToken == token) recordDatagram(slot, keyEpoch, counter, clientAddr, now);
}

bool HotInputDispatcher::submitHotFrame(uint32_t token, uint8_t ctrlIdx, const InputReport& input,
                                        bool record, uint32_t counter, uint64_t clientAddr,
                                        int slotHint,
                                        std::chrono::steady_clock::time_point now) noexcept {
    const int index =
        (slotHint >= 0 && slotHint < static_cast<int>(MAX_SESSIONS) &&
         hot_.tokens[static_cast<size_t>(slotHint)].load(std::memory_order_relaxed) == token)
            ? slotHint
            : hot_.find(token);
    if (index < 0) return false;
    HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    const bool knownIdx = ctrlIdx < MAX_CONTROLLERS_PER_CONN;
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t word = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        if (knownIdx) word = slot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
    });
    if (!stable || slotToken != token) return false;
    if (record) recordDatagram(slot, keyEpoch, counter, clientAddr, now);
    if (!hotSessionInputGamepad(session)) return false;
    if ((word & HOT_CTRL_ACTIVE) == 0) return false;
    const uint32_t serial = word & HOT_CTRL_SERIAL_MASK;
    std::atomic<uint64_t>& frames = inputFrames_[serial];
    frames.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return backend_.submitInput(serial, input);
}

void HotInputDispatcher::updatePostDecryptV4(uint32_t token, uint32_t counter,
                                             uint32_t ipv4NetworkOrder, uint16_t clientPort,
                                             int slotHint,
                                             std::chrono::steady_clock::time_point now) noexcept {
    rx_.enter();
    recordHotDatagram(token, counter, packClientAddr(ipv4NetworkOrder, clientPort), slotHint, now);
    rx_.exit();
}

bool HotInputDispatcher::handleGamepadData(uint32_t token, uint8_t ctrlIdx,
                                           const InputReport& input) noexcept {
    rx_.enter();
    const bool ok = submitHotFrame(token, ctrlIdx, input, false, 0, 0, -1, {});
    rx_.exit();
    return ok;
}

bool HotInputDispatcher::handleGamepadDataAndUpdate(
    uint32_t token, uint32_t counter, uint32_t ipv4NetworkOrder, uint16_t clientPort,
    uint8_t ctrlIdx, const InputReport& input, int slotHint,
    std::chrono::steady_clock::time_point now) noexcept {
    rx_.enter();
    const bool ok = submitHotFrame(token, ctrlIdx, input, true, counter,
                                   packClientAddr(ipv4NetworkOrder, clientPort), slotHint, now);
    rx_.exit();
    return ok;
}

void HotInputDispatcher::answerHeartbeat(uint32_t token, const uint32_t* clientScreenEpoch,
                                         const satellite::screen::ScreenEpoch* screenEpoch,
                                         IScreenNoticePort* screenNotices) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index >= 0) {
        HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
        SessionEndpoint to;
        to.slot = &slot;
        uint32_t slotToken = 0;
        uint32_t session = 0;
        uint16_t bitmap = 0;
        const bool stable = slot.read([&] {
            slotToken = slot.token.load(std::memory_order_relaxed);
            session = slot.session.load(std::memory_order_relaxed);
            slot.loadKey(to.key);
            bitmap = 0;
            for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
                const uint32_t word = slot.ctrl[i].load(std::memory_order_relaxed);
                if ((word & HOT_CTRL_ACTIVE) != 0) bitmap |= static_cast<uint16_t>(1u << i);
            }
        });
        if (stable && slotToken == token) {
            to.token = token;
            const int total = activePads_.load(std::memory_order_relaxed);
            client_.sendHeartbeatAck(to, backend_.isBusOpen(), static_cast<uint8_t>(total),
                                     hotSessionEpoch(session), bitmap);
            if (clientScreenEpoch != nullptr && hotSessionScreen(session) &&
                screenEpoch != nullptr && screenNotices != nullptr) {
                const uint32_t epoch = screenEpoch->current();
                if (epoch != *clientScreenEpoch) screenNotices->sendScreenState(to, epoch);
            }
        }
    }
    rx_.exit();
}

bool HotInputDispatcher::readPad(uint32_t token, uint8_t ctrlIdx, PadRead& out) const noexcept {
    const int index = hot_.find(token);
    if (index < 0) return false;
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    const bool knownIdx = ctrlIdx < MAX_CONTROLLERS_PER_CONN;
    uint32_t slotToken = 0;
    uint32_t word = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        out.keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        out.session = slot.session.load(std::memory_order_relaxed);
        out.row = slot.row.load(std::memory_order_relaxed);
        if (!knownIdx) return;
        word = slot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
        out.info = slot.padInfo[ctrlIdx].load(std::memory_order_relaxed);
        out.gen = slot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        out.stamp = slot.padStamp[ctrlIdx].load(std::memory_order_relaxed);
    });
    if (!stable || slotToken != token) return false;
    out.slot = index;
    out.serial = word & HOT_CTRL_SERIAL_MASK;
    out.active = (word & HOT_CTRL_ACTIVE) != 0 && out.serial >= 1 &&
                 out.serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS);
    return true;
}

void HotInputDispatcher::noteRxWrite() noexcept {
#ifdef SATELLITE_BUILD_TESTS
    const std::thread::id owner = rxOwnerForTest_.load(std::memory_order_relaxed);
    if (owner != std::thread::id{} && owner != std::this_thread::get_id()) {
        foreignRxWrites_.fetch_add(1, std::memory_order_relaxed);
    }
#endif
}

RxPad& HotInputDispatcher::rxPadFor(const PadRead& pad) noexcept {
    RxPad& rx = rxPads_[pad.serial];
    if (rx.ownGen == pad.gen) return rx;
    noteRxWrite();
    rx.ownGen = pad.gen;
    rx.ownFlags = 0;
    rx.micWindowStart = 0;
    rx.micPacketsInWindow = 0;
    rx.beginWrite();
    rx.gen.store(pad.gen, std::memory_order_relaxed);
    rx.flags.store(0, std::memory_order_relaxed);
    rx.endWrite();
    return rx;
}

bool HotInputDispatcher::sessionName(int slot, uint32_t keyEpoch, std::string& out) const {
    const HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
    uint32_t epoch = 0;
    const bool stable = hot.read([&] {
        epoch = hot.keyEpoch.load(std::memory_order_relaxed);
        out = hot.loadName();
    });
    return stable && epoch == keyEpoch;
}

bool HotInputDispatcher::handleMotionData(uint32_t token, uint8_t ctrlIdx,
                                          const MotionReport& report) {
    rx_.enter();
    PadRead pad;
    bool delivered = false;
    if (readPad(token, ctrlIdx, pad) && pad.active) {
        delivered = backend_.submitMotion(pad.serial, report);
        noteRxWrite();
        publishRxMotion(rxPadFor(pad), report, delivered);
    }
    rx_.exit();
    return delivered;
}

bool HotInputDispatcher::handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx,
                                             const BatteryReport& report) {
    if (report.level != BATTERY_LEVEL_UNKNOWN && report.level > 100) return false;
    if (report.status >= BATTERY_STATUS_COUNT) return false;

    rx_.enter();
    PadRead pad;
    const bool accepted = readPad(token, ctrlIdx, pad) && pad.active;
    if (accepted) {
        backend_.submitBattery(pad.serial, report);
        noteRxWrite();
        publishRxBattery(rxPadFor(pad), report);
    }
    rx_.exit();
    return accepted;
}

bool HotInputDispatcher::handleTouchpadData(uint32_t token, uint8_t ctrlIdx,
                                            const TouchpadReport& report, bool mouseAllowed) {
    rx_.enter();
    PadRead pad;
    if (!readPad(token, ctrlIdx, pad) || !pad.active) {
        rx_.exit();
        return false;
    }
    const uint8_t mode = hotPadMode(pad.info);
    noteRxWrite();
    publishRxTouchpad(rxPadFor(pad), report, mode, pad.keyEpoch);

    bool ok = false;
    switch (mode) {
    case TOUCHPAD_MODE_OFF:
        break;
    case TOUCHPAD_MODE_MOUSE:
        if (hotSessionMouse(pad.session) && hotSessionInputInteractive(pad.session) &&
            mouseAllowed) {
            PointerFrame frame;
            frame.serial = pad.serial;
            frame.stamp = pad.stamp;
            frame.slot = pad.slot;
            frame.row = pad.row;
            frame.report = report;
            ok = pointer_.pushFrame(frame);
        }
        break;
    case TOUCHPAD_MODE_DS4:
    default:
        ok = backend_.submitTouchpad(pad.serial, report);
        break;
    }
    rx_.exit();
    return ok;
}

bool HotInputDispatcher::handlePointerData(uint32_t token, const TouchpadReport& report,
                                           bool mouseAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool ok = false;
    if (stable && slotToken == token && hotSessionMouse(session) &&
        hotSessionInputInteractive(session) && mouseAllowed) {
        PointerFrame frame;
        frame.sessionScoped = true;
        frame.stamp = keyEpoch;
        frame.slot = index;
        frame.row = row;
        frame.displayKey = displayKey;
        frame.report = report;
        ok = pointer_.pushFrame(frame);
    }
    rx_.exit();
    return ok;
}

bool HotInputDispatcher::handleKeyboardData(uint32_t token, const KeyboardReport& report,
                                            bool keyboardAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    bool releaseAll = false;
    if (stable && slotToken == token && hotSessionKeyboard(session) &&
        hotSessionInputInteractive(session) && keyboardAllowed) {
        RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
        if (kst.keyEpoch != keyEpoch) {
            kst = RxKeyboardState{};
            kst.keyEpoch = keyEpoch;
        }
        bool duplicate = false;
        if (kst.seenSeq) {
            const auto diff = static_cast<int16_t>(report.seq - kst.maxSeq);
            if (diff == 0) {
                duplicate = true;
            } else if (diff > 0) {
                const auto shift = static_cast<uint32_t>(diff);
                kst.seqMask = (shift >= 64U) ? 1ULL : ((kst.seqMask << shift) | 1ULL);
                kst.maxSeq = report.seq;
            } else {
                const auto age = static_cast<uint32_t>(-diff);
                if (age >= 64U || ((kst.seqMask >> age) & 1ULL) != 0ULL) {
                    duplicate = true;
                } else {
                    kst.seqMask |= (1ULL << age);
                }
            }
        } else {
            kst.seenSeq = true;
            kst.maxSeq = report.seq;
            kst.seqMask = 1ULL;
        }
        if (!duplicate) {
            enqueue = true;
            releaseAll = (report.flags & KEYBOARD_FLAG_RELEASE_ALL) != 0U;
        }
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = releaseAll ? PointerFrame::Kind::ReleaseAllKeys : PointerFrame::Kind::Keyboard;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.keyboard = report;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handleTextData(uint32_t token, const TextReport& report,
                                        bool keyboardAllowed) {
    if (report.utf8Len == 0U || report.utf8Len > report.utf8.size()) return false;
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    if (stable && slotToken == token && hotSessionKeyboard(session) &&
        hotSessionInputInteractive(session) && keyboardAllowed) {
        RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
        if (kst.keyEpoch != keyEpoch) {
            kst = RxKeyboardState{};
            kst.keyEpoch = keyEpoch;
        }
        const bool isNew =
            !kst.seenTextSeq || static_cast<int16_t>(report.seq - kst.maxTextSeq) > 0;
        if (isNew) {
            kst.seenTextSeq = true;
            kst.maxTextSeq = report.seq;
            enqueue = true;
        }
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Text;
    frame.text = report;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handlePointerAbsData(uint32_t token, const PointerAbsReport& report,
                                              bool mouseAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    PointerAbsReport outReport = report;
    if (stable && slotToken == token && hotSessionMouse(session) &&
        hotSessionInputInteractive(session) && mouseAllowed) {
        if ((outReport.flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U &&
            (outReport.wheelV != 0 || outReport.wheelH != 0)) {
            RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
            if (kst.keyEpoch != keyEpoch) {
                kst = RxKeyboardState{};
                kst.keyEpoch = keyEpoch;
            }
            const bool isNew =
                !kst.seenAbsScrollSeq || static_cast<int16_t>(report.seq - kst.maxAbsScrollSeq) > 0;
            if (isNew) {
                kst.seenAbsScrollSeq = true;
                kst.maxAbsScrollSeq = report.seq;
            } else {
                outReport.wheelV = 0;
                outReport.wheelH = 0;
            }
        }
        enqueue = true;
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::AbsPointer;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.abs = outReport;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handlePointerRelData(uint32_t token, const PointerRelReport& report,
                                              bool mouseAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && mouseAllowed;
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::RawRel;
    frame.stamp = keyEpoch;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.sessionScoped = true;
    frame.rawRelative = true;
    frame.rawRel = report;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handleTouchData(uint32_t token, const TouchReport& report,
                                         bool mouseAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && mouseAllowed;
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Touch;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.touch = report;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handlePenData(uint32_t token, const PenReport& report, bool mouseAllowed) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && mouseAllowed;
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Pen;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.pen = report;
    return pointer_.pushFrame(frame);
}

bool HotInputDispatcher::handleClipboardData(uint32_t token, const ClipboardMessage& msg,
                                             bool clipboardAllowed) {
    if (!clipboardAllowed) return false;
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionClipboard(session);
    rx_.exit();
    if (!allowed) return false;
    return pendingClipboard_->push(PendingClipboardEvent{token, msg});
}

bool HotInputDispatcher::handleSessionModeData(uint32_t token, const SessionModeMessage& msg) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionScreen(session);
    rx_.exit();
    if (!allowed) return false;
    return pendingSessionMode_.push(PendingSessionModeEvent{token, msg});
}

bool HotInputDispatcher::handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq,
                                        const uint8_t* opus, size_t opusLen,
                                        bool micPolicyAllowed) {
    if (opus == nullptr || opusLen == 0) return false;

    rx_.enter();
    PadRead pad;
    if (!readPad(token, ctrlIdx, pad)) {
        rx_.exit();
        return false;
    }

    uint8_t cause = 0;
    if (!pad.active) {
        cause = MIC_DROP_LOG_NO_CONTROLLER;
    } else if ((hotPadCaps(pad.info) & CAP_MIC) == 0) {
        cause = MIC_DROP_LOG_NO_CAP;
    } else if (!micPolicyAllowed) {
        cause = MIC_DROP_LOG_HOST_DISABLED;
    } else {
        RxPad& rx = rxPadFor(pad);
        const auto now = std::chrono::steady_clock::now();
        if (rx.micPacketsInWindow == 0 ||
            now - hotTime(rx.micWindowStart) >= std::chrono::seconds(1)) {
            rx.micWindowStart = hotTicks(now);
            rx.micPacketsInWindow = 0;
        }
        if (rx.micPacketsInWindow >= MIC_AUDIO_MAX_PACKETS_PER_SEC) {
            cause = MIC_DROP_LOG_RATE_LIMIT;
        } else {
            rx.micPacketsInWindow++;
        }
    }
    rx_.exit();

    if (cause != 0) return dropMicFrame(pad, ctrlIdx, cause);
    return handOverMicFrame(pad, ctrlIdx, seq, opus, opusLen);
}

bool HotInputDispatcher::dropMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint8_t cause) {
    audio_.bumpMicDropped();
    RxSession& session = rxSessions_[static_cast<size_t>(pad.slot)];
    if (session.keyEpoch != pad.keyEpoch) {
        session.keyEpoch = pad.keyEpoch;
        session.micDropLogged = 0;
    }
    if ((session.micDropLogged & cause) != 0) return false;
    std::string name;
    if (!sessionName(pad.slot, pad.keyEpoch, name)) return false;
    session.micDropLogged |= cause;
    std::string why;
    if (cause == MIC_DROP_LOG_NO_CONTROLLER) {
        why = "no such bound controller";
    } else if (cause == MIC_DROP_LOG_NO_CAP) {
        why = "sender never advertised the mic cap";
    } else if (cause == MIC_DROP_LOG_HOST_DISABLED) {
        why = "controller microphone is off on the host";
    } else {
        why = "more than " + std::to_string(MIC_AUDIO_MAX_PACKETS_PER_SEC) + " packets/s";
    }
    log_.logMsg(LogLevel::WARN, "service",
                "Mic audio from " + name + " controller #" + std::to_string(ctrlIdx) +
                    " dropped: " + why);
    return false;
}

bool HotInputDispatcher::handOverMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint16_t seq,
                                          const uint8_t* opus, size_t opusLen) {
    if (opusLen > MIC_PACKET_MAX_BYTES) {
        mic_.noteRejected();
        return false;
    }
    MicPacket* packet = mic_.claim();
    if (packet == nullptr) {
        audio_.bumpMicDropped();
        return false;
    }
    packet->serial = pad.serial;
    packet->gen = pad.gen;
    packet->slot = pad.slot;
    packet->ctrlIdx = ctrlIdx;
    packet->keyEpoch = pad.keyEpoch;
    packet->seq = seq;
    packet->length = static_cast<uint16_t>(opusLen);
    std::memcpy(packet->bytes, opus, opusLen);
    mic_.publish();
    return true;
}

bool HotInputDispatcher::readRxPadForSnapshot(uint32_t serial, RxPadView& out) const noexcept {
    if (serial < 1 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    for (int attempt = 0; attempt < RX_READ_ATTEMPTS; attempt++) {
        if (rxPads_[serial].read(out)) return true;
        std::this_thread::yield();
    }
    return false;
}

#ifdef SATELLITE_BUILD_TESTS
void HotInputDispatcher::resetMicRateWindowForTest(uint32_t serial, uint32_t plugGen) noexcept {
    if (serial >= 1 && serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        RxPad& rx = rxPads_[serial];
        if (rx.ownGen != plugGen) return;
        rx.micWindowStart = 0;
        rx.micPacketsInWindow = 0;
    }
}
#endif

} // namespace satellite::session
