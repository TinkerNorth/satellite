// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pointer_worker.h"

#include "core/tracked_mutex.h"

namespace {

constexpr int NAME_READ_ATTEMPTS = 64;

} // namespace

PointerMotion touchpadPointerMotion(const TouchpadReport& prev, bool prevValid,
                                    const TouchpadReport& report, float& remX, float& remY) {
    PointerMotion motion;
    const bool hasMicros = (report.eventTimeUs != 0U) && (prev.eventTimeUs != 0U);
    const int32_t dtUs =
        hasMicros ? static_cast<int32_t>(report.eventTimeUs - prev.eventTimeUs) : 0;
    const auto dtMs = static_cast<int32_t>(report.eventTimeMs - prev.eventTimeMs);
    const bool timeAdvanced = hasMicros ? (dtUs > 0) : (dtMs > 0);
    const bool gapExceeded =
        hasMicros ? (dtUs > TOUCHPAD_MOUSE_MAX_GAP_MS * 1000) : (dtMs > TOUCHPAD_MOUSE_MAX_GAP_MS);

    const bool continuous = prevValid && prev.finger0.active && report.finger0.active &&
                            prev.finger0.trackingId == report.finger0.trackingId;
    if (continuous) {
        if (gapExceeded) {
            remX = 0.0f;
            remY = 0.0f;
        } else if (timeAdvanced) {
            // Clamp effective interval to >= 1 ms so 2-8 kHz microsecond samples never
            // divide by zero or explode acceleration while preserving every delta.
            const float effectiveMs = hasMicros ? std::max(static_cast<float>(dtUs) / 1000.0f, 1.0f)
                                                : static_cast<float>(dtMs);
            const float scale = static_cast<float>(TOUCHPAD_MOUSE_REFERENCE_MS) / effectiveMs;
            const float fx = static_cast<float>(report.finger0.x - prev.finger0.x) *
                                 TOUCHPAD_MOUSE_SENSITIVITY * scale +
                             remX;
            const float fy = static_cast<float>(report.finger0.y - prev.finger0.y) *
                                 TOUCHPAD_MOUSE_SENSITIVITY * scale +
                             remY;
            motion.dx = static_cast<int>(fx);
            motion.dy = static_cast<int>(fy);
            remX = fx - static_cast<float>(motion.dx);
            remY = fy - static_cast<float>(motion.dy);
        }
    } else {
        remX = 0.0f;
        remY = 0.0f;
    }
    motion.buttons.left = report.buttonPressed;
    motion.buttons.right = report.rightPressed;
    motion.buttons.middle = report.middlePressed;
    motion.wheel = report.scrollV;
    motion.wheelH = report.scrollH;
    if (prevValid && !timeAdvanced) {
        motion.wheel = 0;
        motion.wheelH = 0;
    }
    motion.buttonsChanged =
        prevValid ? (prev.buttonPressed != report.buttonPressed ||
                     prev.rightPressed != report.rightPressed ||
                     prev.middlePressed != report.middlePressed)
                  : (report.buttonPressed || report.rightPressed || report.middlePressed);
    return motion;
}

PointerWorker::PointerWorker(IGamepadPort& backend, ILogPort& log, HotTable& hot, RxEpoch* rx,
                             IClientPort* client, MouseAllowedFn mouseAllowed)
    : backend_(backend), log_(log), hot_(hot), rx_(rx), client_(client),
      mouseAllowed_(std::move(mouseAllowed)) {
    thread_ = std::thread([this] { run(); });
}

PointerWorker::~PointerWorker() {
    stopping_.store(true, std::memory_order_seq_cst);
    wake_.notify();
    if (thread_.joinable()) thread_.join();
}

bool PointerWorker::pushFrame(const PointerFrame& frame) {
    if (!frames_->push(frame)) return false;
    wake_.notify();
    return true;
}

void PointerWorker::post(const PointerCommand& command) {
    if (!commands_->push(command)) {
        // Never spin-yield (callers may hold service.state): escalate any
        // dropped release to ReleaseAll or record Retry in lock-free atomics.
        if (command.kind == PointerCommand::Kind::Retry) {
            overflowRetry_.store(true, std::memory_order_seq_cst);
        } else if (command.kind == PointerCommand::Kind::Release ||
                   command.kind == PointerCommand::Kind::ReleaseSession ||
                   command.kind == PointerCommand::Kind::ReleaseAll) {
            overflowReleaseAll_.store(true, std::memory_order_seq_cst);
        }
    }
    wake_.notify();
}

bool PointerWorker::retryPending() const { return retryPending_.load(std::memory_order_acquire); }

PointerCounts PointerWorker::counts() const {
    PointerCounts c;
    c.injected = injected_.load(std::memory_order_relaxed);
    c.refused = refused_.load(std::memory_order_relaxed);
    return c;
}

void PointerWorker::run() {
    ScopedThreadRole role(ThreadRole::Pointer);
    for (;;) {
        bool worked = false;
        PendingSubmit pending;
        PointerFrame frame;
        while (frames_->pop(frame)) {
            if (commands_->depth() != 0 || overflowReleaseAll_.load(std::memory_order_seq_cst) ||
                overflowRetry_.load(std::memory_order_seq_cst)) {
                flushPending(pending);
                drainCommands();
            }
            process(frame, pending);
            framesDone_.fetch_add(1, std::memory_order_release);
            worked = true;
        }
        flushPending(pending);
        if (drainCommands()) worked = true;
        if (worked) continue;
        if (stopping_.load(std::memory_order_seq_cst)) return;
        wake_.sleepUnless([this] { return hasWork(); });
    }
}

bool PointerWorker::hasWork() const {
    return !frames_->empty() || commands_->depth() != 0 ||
           overflowReleaseAll_.load(std::memory_order_seq_cst) ||
           overflowRetry_.load(std::memory_order_seq_cst) ||
           stopping_.load(std::memory_order_seq_cst);
}

bool PointerWorker::drainCommands() {
    bool any = false;
    PointerCommand command;
    while (commands_->pop(command)) {
        apply(command);
        commandsDone_.fetch_add(1, std::memory_order_release);
        any = true;
    }
    if (overflowReleaseAll_.exchange(false, std::memory_order_seq_cst)) {
        PointerCommand releaseAll;
        releaseAll.kind = PointerCommand::Kind::ReleaseAll;
        apply(releaseAll);
        commandsDone_.fetch_add(1, std::memory_order_release);
        any = true;
    }
    if (overflowRetry_.exchange(false, std::memory_order_seq_cst)) {
        PointerCommand retry;
        retry.kind = PointerCommand::Kind::Retry;
        apply(retry);
        commandsDone_.fetch_add(1, std::memory_order_release);
        any = true;
    }
    return any;
}

void PointerWorker::flushPending(PendingSubmit& pending) {
    if (!pending.active) return;
    const bool ok = submit(pending.dx, pending.dy, pending.wheel, pending.wheelH);
    retryPending_.store(!ok, std::memory_order_release);
    if (pending.hadChange) { record(pending.slot, pending.row, ok); }
    lastFrameOk_.store(ok, std::memory_order_release);
    pending = {};
}

void PointerWorker::process(const PointerFrame& frame, PendingSubmit& pending) {
    if (frame.kind == PointerFrame::Kind::Keyboard) {
        flushPending(pending);
        const bool ok = backend_.submitKeyboard(frame.keyboard.hidUsage, frame.keyboard.modifiers,
                                                frame.keyboard.flags);
        lastFrameOk_.store(ok, std::memory_order_release);
        return;
    }
    if (frame.kind == PointerFrame::Kind::ReleaseAllKeys) {
        flushPending(pending);
        backend_.releaseAllKeys();
        lastFrameOk_.store(true, std::memory_order_release);
        return;
    }
    if (frame.kind == PointerFrame::Kind::Text) {
        flushPending(pending);
        const bool ok = backend_.submitText(frame.text.text());
        lastFrameOk_.store(ok, std::memory_order_release);
        return;
    }
    if (mouseAllowed_ && !mouseAllowed_()) {
        flushPending(pending);
        releaseAllButtons();
        lastFrameOk_.store(false, std::memory_order_release);
        return;
    }
    if (frame.kind == PointerFrame::Kind::AbsPointer) {
        flushPending(pending);
        const bool ok =
            backend_.submitAbsolutePointer(frame.abs.xNorm, frame.abs.yNorm, frame.abs.buttons,
                                           frame.abs.flags, frame.abs.wheelV, frame.abs.wheelH);
        lastFrameOk_.store(ok, std::memory_order_release);
        return;
    }
    if (frame.kind == PointerFrame::Kind::Touch) {
        flushPending(pending);
        const bool ok = backend_.submitTouch(frame.touch);
        lastFrameOk_.store(ok, std::memory_order_release);
        return;
    }
    if (frame.kind == PointerFrame::Kind::Pen) {
        flushPending(pending);
        const bool ok = backend_.submitPen(frame.pen);
        lastFrameOk_.store(ok, std::memory_order_release);
        return;
    }
    if (frame.sessionScoped) {
        if (frame.slot < 0 || static_cast<size_t>(frame.slot) >= MAX_SESSIONS) {
            flushPending(pending);
            lastFrameOk_.store(false, std::memory_order_release);
            return;
        }
    } else if (frame.serial == 0 || frame.serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        flushPending(pending);
        lastFrameOk_.store(false, std::memory_order_release);
        return;
    }
    Pad& pad =
        frame.sessionScoped ? sessionPads_[static_cast<size_t>(frame.slot)] : pads_[frame.serial];
    if (frame.stamp < pad.releaseStamp) {
        flushPending(pending);
        lastFrameOk_.store(false, std::memory_order_release);
        return;
    }
    if (pad.stamp != frame.stamp) {
        pad.stamp = frame.stamp;
        pad.prevValid = false;
        pad.remX = 0.0f;
        pad.remY = 0.0f;
    }
    PointerMotion motion;
    if (frame.kind == PointerFrame::Kind::RawRel || frame.rawRelative) {
        motion.dx = frame.rawRel.dx;
        motion.dy = frame.rawRel.dy;
        motion.wheel = frame.rawRel.wheelV;
        motion.wheelH = frame.rawRel.wheelH;
        const bool hasButtons = (frame.rawRel.flags & POINTER_REL_FLAG_HAS_BUTTONS) != 0U;
        motion.buttons = hasButtons ? frame.rawRel.buttons : pad.buttons;
        motion.buttonsChanged = hasButtons && (pad.buttons.left != motion.buttons.left ||
                                               pad.buttons.right != motion.buttons.right ||
                                               pad.buttons.middle != motion.buttons.middle ||
                                               pad.buttons.back != motion.buttons.back ||
                                               pad.buttons.forward != motion.buttons.forward);
    } else {
        const TouchpadReport prev = pad.prev;
        const bool prevValid = pad.prevValid;
        pad.prev = frame.report;
        pad.prevValid = true;
        motion = touchpadPointerMotion(prev, prevValid, frame.report, pad.remX, pad.remY);
    }

    // Flush any coalesced motion from a different session or before a button edge
    // so press/release events always land at their exact cursor coordinates.
    if (pending.active &&
        (pending.slot != frame.slot || pending.row != frame.row || motion.buttonsChanged)) {
        flushPending(pending);
    }

    pad.buttons = motion.buttons;
    const bool hasChange = motion.dx != 0 || motion.dy != 0 || motion.wheel != 0 ||
                           motion.wheelH != 0 || motion.buttonsChanged;

    if (motion.buttonsChanged || frames_->empty()) {
        pending.active = true;
        pending.dx += motion.dx;
        pending.dy += motion.dy;
        pending.wheel += motion.wheel;
        pending.wheelH += motion.wheelH;
        pending.slot = frame.slot;
        pending.row = frame.row;
        pending.hadChange = pending.hadChange || hasChange;
        flushPending(pending);
    } else {
        // High-polling-rate (2-8 kHz) motion coalescing: accumulate deltas while
        // more frames are already queued in frames_ and buttons remain steady.
        pending.active = true;
        pending.dx += motion.dx;
        pending.dy += motion.dy;
        pending.wheel += motion.wheel;
        pending.wheelH += motion.wheelH;
        pending.slot = frame.slot;
        pending.row = frame.row;
        pending.hadChange = pending.hadChange || hasChange;
    }
}

void PointerWorker::releaseAllButtons() {
    bool anyHeld = false;
    const auto clearPad = [&anyHeld](Pad& pad) {
        if (pad.buttons.left || pad.buttons.right || pad.buttons.middle || pad.buttons.back ||
            pad.buttons.forward) {
            anyHeld = true;
        }
        pad.buttons = MouseButtons{};
        pad.prevValid = false;
        pad.remX = 0.0f;
        pad.remY = 0.0f;
    };
    for (Pad& pad : pads_) clearPad(pad);
    for (Pad& pad : sessionPads_) clearPad(pad);
    if (anyHeld) retryPending_.store(!submit(0, 0, 0), std::memory_order_release);
}

void PointerWorker::apply(const PointerCommand& command) {
    switch (command.kind) {
    case PointerCommand::Kind::Release: {
        Pad& pad = pads_[command.serial];
        if (command.stamp > pad.releaseStamp) pad.releaseStamp = command.stamp;
        const bool anyHeld = pad.buttons.left || pad.buttons.right || pad.buttons.middle ||
                             pad.buttons.back || pad.buttons.forward;
        pad.buttons = MouseButtons{};
        if (!anyHeld) return;
        retryPending_.store(!submit(0, 0, 0), std::memory_order_release);
        return;
    }
    case PointerCommand::Kind::ReleaseSession: {
        if (command.slot < 0 || static_cast<size_t>(command.slot) >= MAX_SESSIONS) return;
        Pad& pad = sessionPads_[static_cast<size_t>(command.slot)];
        if (command.stamp > pad.releaseStamp) pad.releaseStamp = command.stamp;
        const bool anyHeld = pad.buttons.left || pad.buttons.right || pad.buttons.middle ||
                             pad.buttons.back || pad.buttons.forward;
        pad.buttons = MouseButtons{};
        pad.prevValid = false;
        pad.remX = 0.0f;
        pad.remY = 0.0f;
        if (!anyHeld) return;
        retryPending_.store(!submit(0, 0, 0), std::memory_order_release);
        return;
    }
    case PointerCommand::Kind::ReleaseAll:
        releaseAllButtons();
        return;
    case PointerCommand::Kind::Retry:
        if (!retryPending_.load(std::memory_order_acquire)) return;
        retryPending_.store(!submit(0, 0, 0), std::memory_order_release);
        return;
    case PointerCommand::Kind::BackdateRefusalLog:
        session(command.slot, command.row).refusalLoggedAt =
            std::chrono::steady_clock::now() - std::chrono::seconds(command.seconds);
        return;
    case PointerCommand::Kind::BackdateRefusalNotify:
        session(command.slot, command.row).refusedNotifiedAt =
            std::chrono::steady_clock::now() - std::chrono::seconds(command.seconds);
        return;
    }
}

bool PointerWorker::submit(int dx, int dy, int wheel, int wheelH) {
    MouseButtons held;
    for (const Pad& pad : pads_) {
        held.left = held.left || pad.buttons.left;
        held.right = held.right || pad.buttons.right;
        held.middle = held.middle || pad.buttons.middle;
        held.back = held.back || pad.buttons.back;
        held.forward = held.forward || pad.buttons.forward;
    }
    for (const Pad& pad : sessionPads_) {
        held.left = held.left || pad.buttons.left;
        held.right = held.right || pad.buttons.right;
        held.middle = held.middle || pad.buttons.middle;
        held.back = held.back || pad.buttons.back;
        held.forward = held.forward || pad.buttons.forward;
    }
    return backend_.submitRelativeMouseEx(dx, dy, held, wheel, wheelH);
}

PointerWorker::Session& PointerWorker::session(int slot, uint32_t row) {
    Session& s = sessions_[static_cast<size_t>(slot)];
    if (s.row != row) {
        s = Session{};
        s.row = row;
    }
    return s;
}

bool PointerWorker::deviceName(int slot, uint32_t row, std::string& out) const {
    const HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
    for (int attempt = 0; attempt < NAME_READ_ATTEMPTS; attempt++) {
        uint32_t seenRow = 0;
        const bool stable = hot.read([&] {
            seenRow = hot.row.load(std::memory_order_relaxed);
            out = hot.loadName();
        });
        if (stable) return seenRow == row;
        std::this_thread::yield();
    }
    return false;
}

bool PointerWorker::sendPointerRefused(int slot, uint32_t row, uint8_t state) {
    if (client_ == nullptr || rx_ == nullptr) return false;
    if (slot < 0 || static_cast<size_t>(slot) >= MAX_SESSIONS) return false;
    HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
    for (int attempt = 0; attempt < NAME_READ_ATTEMPTS; attempt++) {
        rx_->enter(RX_POINTER_PARTICIPANT);
        SessionEndpoint to;
        uint32_t token = 0;
        uint32_t seenRow = 0;
        uint32_t sessionWord = 0;
        const bool stable = hot.read([&] {
            token = hot.token.load(std::memory_order_relaxed);
            seenRow = hot.row.load(std::memory_order_relaxed);
            sessionWord = hot.session.load(std::memory_order_relaxed);
            hot.loadKey(to.key);
        });
        bool sent = false;
        if (stable && token != 0 && seenRow == row && hotSessionV5Pointer(sessionWord)) {
            to.token = token;
            to.slot = &hot;
            client_->sendPointerRefused(to, state);
            sent = true;
        }
        rx_->exit(RX_POINTER_PARTICIPANT);
        if (stable) return sent;
        std::this_thread::yield();
    }
    return false;
}

void PointerWorker::record(int slot, uint32_t row, bool ok) {
    Session& s = session(slot, row);
    const auto now = std::chrono::steady_clock::now();
    std::string name;
    if (ok) {
        injected_.fetch_add(1, std::memory_order_relaxed);
        if (s.refusedNotified) {
            sendPointerRefused(slot, row, POINTER_REFUSED_CLEARED);
            s.refusedNotified = false;
        }
        if (s.refusalLogged && deviceName(slot, row, name)) {
            log_.logMsg(LogLevel::INFO, "service",
                        "Host is accepting pointer input for " + name + " again after " +
                            std::to_string(s.refusedRun) +
                            (s.refusedRun == 1 ? " refused frame" : " refused frames"));
        }
        s.refusedRun = 0;
        s.refusalLogged = false;
        return;
    }
    refused_.fetch_add(1, std::memory_order_relaxed);
    s.refusedRun++;
    const bool notifyDue =
        !s.refusedNotified ||
        now - s.refusedNotifiedAt >= std::chrono::seconds(POINTER_REFUSED_RESEND_INTERVAL_SEC);
    if (notifyDue && sendPointerRefused(slot, row, POINTER_REFUSED_ACTIVE)) {
        s.refusedNotified = true;
        s.refusedNotifiedAt = now;
    }
    if (s.refusedRun != 1) return;
    const bool loggedBefore = s.refusalLoggedAt.time_since_epoch().count() != 0;
    if (loggedBefore &&
        now - s.refusalLoggedAt < std::chrono::seconds(POINTER_REFUSAL_LOG_INTERVAL_SEC)) {
        return;
    }
    if (!deviceName(slot, row, name)) return;
    s.refusalLoggedAt = now;
    s.refusalLogged = true;
    log_.logMsg(LogLevel::WARN, "service",
                "Host refused to inject pointer input for " + name +
                    "; the frames arrive but the OS drops them (on Windows this happens while "
                    "the foreground window belongs to a process with higher privileges than "
                    "Satellite)");
}

#ifdef SATELLITE_BUILD_TESTS
bool PointerWorker::drainForTest() {
    constexpr auto DRAIN_LIMIT = std::chrono::seconds(10);
    const uint64_t frames = frames_->pushed();
    const uint64_t commands = commands_->enqueued();
    wake_.notify();
    const auto deadline = std::chrono::steady_clock::now() + DRAIN_LIMIT;
    while (framesDone_.load(std::memory_order_acquire) < frames ||
           commandsDone_.load(std::memory_order_acquire) < commands) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
    }
    const uint64_t done = framesDone_.load(std::memory_order_acquire);
    const bool processed = done != framesAtLastDrain_;
    framesAtLastDrain_ = done;
    return processed && lastFrameOk_.load(std::memory_order_acquire);
}

std::thread::id PointerWorker::threadIdForTest() const { return thread_.get_id(); }
#endif
