// SPDX-License-Identifier: LGPL-3.0-or-later

#include "SharedMemoryBridge.h"

#include <cstring>

namespace satellite::vdisplay {

SharedMemoryBridge::SharedMemoryBridge() noexcept {
    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) != 0 && freq.QuadPart > 0) {
        qpcFreq_ = static_cast<uint64_t>(freq.QuadPart);
    }
}

SharedMemoryBridge::~SharedMemoryBridge() { detach(); }

uint64_t SharedMemoryBridge::nowQpcUs() const noexcept {
    if (qpcFreq_ == 0ULL) return 0ULL;
    LARGE_INTEGER now{};
    if (QueryPerformanceCounter(&now) == 0 || now.QuadPart <= 0) return 0ULL;
    return satellite::screen::qpcDeltaToUs(static_cast<uint64_t>(now.QuadPart), 0ULL, qpcFreq_);
}

NTSTATUS SharedMemoryBridge::attach(const VDisplayAttachIpcRequest& req, uint32_t capabilitiesMask,
                                    DeviceContext* ownerCtx) noexcept {
    detach();
    ownerCtx_ = ownerCtx;

    const auto toHandle = [](uint64_t raw) noexcept -> HANDLE {
        return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(raw));
    };

    controlSection_ = toHandle(req.controlSectionHandle);
    auRingSection_ = toHandle(req.auRingSectionHandle);
    cursorSection_ = toHandle(req.cursorSectionHandle);
    orderEvent_ = toHandle(req.orderEventHandle);
    auReadyEvent_ = toHandle(req.auReadyEventHandle);
    cursorEvent_ = toHandle(req.cursorEventHandle);

    if (controlSection_ == nullptr || auRingSection_ == nullptr || cursorSection_ == nullptr ||
        orderEvent_ == nullptr || auReadyEvent_ == nullptr || cursorEvent_ == nullptr) {
        closeHandles();
        return STATUS_INVALID_HANDLE;
    }

    const size_t minRingBytes = satellite::screen::vdisplayAuRingBytes();
    auRingBytes_ = req.auRingBytes >= minRingBytes ? req.auRingBytes : minRingBytes;

    controlView_ = static_cast<satellite::screen::VDisplayControlBlock*>(
        MapViewOfFile(controlSection_, FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U,
                      satellite::screen::VDISPLAY_CONTROL_SECTION_BYTES));
    auRingView_ = static_cast<uint8_t*>(
        MapViewOfFile(auRingSection_, FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U, auRingBytes_));
    cursorView_ =
        static_cast<uint8_t*>(MapViewOfFile(cursorSection_, FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U,
                                            satellite::screen::VDISPLAY_CURSOR_SECTION_BYTES));

    if (controlView_ == nullptr || auRingView_ == nullptr || cursorView_ == nullptr) {
        detach();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    satellite::screen::initControlBlock(*controlView_, SATELLITE_VDISPLAY_DRIVER_VERSION,
                                        capabilitiesMask);
    if (!satellite::screen::validateAuRing(std::span<const uint8_t>(auRingView_, auRingBytes_))) {
        if (!satellite::screen::initAuRing(std::span<uint8_t>(auRingView_, auRingBytes_))) {
            detach();
            return STATUS_DATA_ERROR;
        }
    }

    lastObservedHostHeartbeatUs_ = 0ULL;
    lastHeartbeatChangeQpcUs_ = nowQpcUs();
    stopWatchdog_.store(false, std::memory_order_release);
    watchdogStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    attached_.store(true, std::memory_order_release);

    if (watchdogStopEvent_ != nullptr) {
        watchdogThread_ = std::thread([this]() { heartbeatWatchdogLoop(); });
    }
    return STATUS_SUCCESS;
}

void SharedMemoryBridge::detach() noexcept {
    attached_.store(false, std::memory_order_release);
    stopWatchdog_.store(true, std::memory_order_release);
    if (watchdogStopEvent_ != nullptr) SetEvent(watchdogStopEvent_);
    if (watchdogThread_.joinable() && watchdogThread_.get_id() != std::this_thread::get_id()) {
        watchdogThread_.join();
    } else if (watchdogThread_.joinable()) {
        watchdogThread_.detach();
    }
    if (watchdogStopEvent_ != nullptr) {
        CloseHandle(watchdogStopEvent_);
        watchdogStopEvent_ = nullptr;
    }
    if (controlView_ != nullptr) {
        UnmapViewOfFile(controlView_);
        controlView_ = nullptr;
    }
    if (auRingView_ != nullptr) {
        UnmapViewOfFile(auRingView_);
        auRingView_ = nullptr;
    }
    if (cursorView_ != nullptr) {
        UnmapViewOfFile(cursorView_);
        cursorView_ = nullptr;
    }
    auRingBytes_ = 0U;
    closeHandles();
    ownerCtx_ = nullptr;
}

void SharedMemoryBridge::closeHandles() noexcept {
    auto closeOne = [](HANDLE& h) noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) { CloseHandle(h); }
        h = nullptr;
    };
    closeOne(controlSection_);
    closeOne(auRingSection_);
    closeOne(cursorSection_);
    closeOne(orderEvent_);
    closeOne(auReadyEvent_);
    closeOne(cursorEvent_);
}

bool SharedMemoryBridge::readLatestOrder(
    satellite::screen::VDisplayOrderSnapshot& out) const noexcept {
    if (!attached() || controlView_ == nullptr) return false;
    return satellite::screen::readOrderMailbox(controlView_->order, out);
}

void SharedMemoryBridge::publishStatus(
    const satellite::screen::VDisplayStatusSnapshot& snap) noexcept {
    if (!attached() || controlView_ == nullptr) return;
    satellite::screen::VDisplayStatusSnapshot stamped = snap;
    stamped.driverHeartbeatUs = nowQpcUs();
    stamped.qpcFrequency = qpcFreq_;
    satellite::screen::writeDriverStatus(controlView_->status, stamped);
}

bool SharedMemoryBridge::publishAccessUnit(const satellite::screen::VDisplayAuSlotHeader& hdr,
                                           std::span<const uint8_t> payload) noexcept {
    if (!attached() || auRingView_ == nullptr) return false;
    const bool ok =
        satellite::screen::pushAuRing(std::span<uint8_t>(auRingView_, auRingBytes_), hdr, payload);
    if (ok && auReadyEvent_ != nullptr) SetEvent(auReadyEvent_);
    return ok;
}

void SharedMemoryBridge::notifySurfaceReady() noexcept {
    if (!attached() || controlView_ == nullptr) return;
    controlView_->surfaceSeq.fetch_add(1ULL, std::memory_order_acq_rel);
    if (auReadyEvent_ != nullptr) SetEvent(auReadyEvent_);
}

bool SharedMemoryBridge::publishCursor(const satellite::screen::VDisplayCursorSnapshot& meta,
                                       std::span<const uint8_t> shapeBytes) noexcept {
    if (!attached() || cursorView_ == nullptr) return false;
    const bool ok = satellite::screen::writeCursorSection(
        std::span<uint8_t>(cursorView_, satellite::screen::VDISPLAY_CURSOR_SECTION_BYTES), meta,
        shapeBytes);
    if (ok && cursorEvent_ != nullptr) SetEvent(cursorEvent_);
    return ok;
}

void SharedMemoryBridge::heartbeatWatchdogLoop() {
    while (!stopWatchdog_.load(std::memory_order_acquire)) {
        if (WaitForSingleObject(watchdogStopEvent_, 250U) == WAIT_OBJECT_0) break;
        if (!attached() || controlView_ == nullptr) continue;

        satellite::screen::VDisplayOrderSnapshot order{};
        const uint64_t nowUs = nowQpcUs();
        if (satellite::screen::readOrderMailbox(controlView_->order, order) &&
            order.hostHeartbeatUs != 0ULL) {
            if (order.hostHeartbeatUs != lastObservedHostHeartbeatUs_) {
                lastObservedHostHeartbeatUs_ = order.hostHeartbeatUs;
                lastHeartbeatChangeQpcUs_ = nowUs;
            } else if (nowUs > lastHeartbeatChangeQpcUs_ &&
                       (nowUs - lastHeartbeatChangeQpcUs_) >= HEARTBEAT_WATCHDOG_TIMEOUT_US) {
                // Secondary Layer-3 safety net: host heartbeat expired while handle
                // stayed open. Mark STALLED and depart virtual monitor cleanly.
                satellite::screen::VDisplayStatusSnapshot stalled{};
                stalled.state = satellite::screen::VDISPLAY_STATE_STALLED;
                stalled.lastErrorCode = static_cast<int64_t>(STATUS_IO_TIMEOUT);
                publishStatus(stalled);
                if (ownerCtx_ != nullptr) { onBrokerHandleClosed(ownerCtx_); }
                break;
            }
        }
    }
}

} // namespace satellite::vdisplay
