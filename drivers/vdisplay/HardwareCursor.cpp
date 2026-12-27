// SPDX-License-Identifier: LGPL-3.0-or-later

#include "HardwareCursor.h"

#include "SharedMemoryBridge.h"

#include <algorithm>
#include <cstring>

namespace satellite::vdisplay {

namespace {

satellite::screen::CursorShapeKind mapCursorType(IDDCX_CURSOR_SHAPE_TYPE type) noexcept {
    switch (type) {
    case IDDCX_CURSOR_SHAPE_TYPE_ALPHA:
        return satellite::screen::CursorShapeKind::Color;
    case IDDCX_CURSOR_SHAPE_TYPE_MASKED_COLOR:
        return satellite::screen::CursorShapeKind::MaskedColor;
    case IDDCX_CURSOR_SHAPE_TYPE_UNINITIALIZED:
    default:
        return satellite::screen::CursorShapeKind::None;
    }
}

} // namespace

HardwareCursorChannel::HardwareCursorChannel(DeviceContext* ctx, HANDLE cursorDirtyEvent)
    : ctx_(ctx), cursorDirtyEvent_(cursorDirtyEvent),
      overlayState_(std::make_unique<LockFreeOverlayState>()) {
    queryShapeBuf_.resize(satellite::screen::VDISPLAY_CURSOR_MAX_SHAPE_BYTES, 0U);
}

HardwareCursorChannel::~HardwareCursorChannel() { stop(); }

NTSTATUS HardwareCursorChannel::start(IDDCX_MONITOR monitor) noexcept {
    stop();
    if (monitor == nullptr) return STATUS_INVALID_PARAMETER;
    monitor_ = monitor;

    newCursorEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (newCursorEvent_ == nullptr || stopEvent_ == nullptr) {
        stop();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    IDDCX_CURSOR_CAPS cursorCaps{};
    cursorCaps.Size = sizeof(cursorCaps);
    cursorCaps.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_FULL;
    cursorCaps.AlphaCursorSupport = TRUE;
    cursorCaps.MaxX = satellite::screen::VDISPLAY_CURSOR_MAX_DIM;
    cursorCaps.MaxY = satellite::screen::VDISPLAY_CURSOR_MAX_DIM;

    IDARG_IN_SETUP_HWCURSOR setupIn{};
    setupIn.CursorInfo = cursorCaps;
    setupIn.hNewCursorDataAvailable = newCursorEvent_;

    const NTSTATUS status = IddCxMonitorSetupHardwareCursor(monitor_, &setupIn);
    if (!NT_SUCCESS(status)) {
        stop();
        return status;
    }

    running_.store(true, std::memory_order_release);
    cursorThread_ = std::thread([this]() { cursorLoop(); });
    return STATUS_SUCCESS;
}

void HardwareCursorChannel::stop() noexcept {
    running_.store(false, std::memory_order_release);
    if (stopEvent_ != nullptr) SetEvent(stopEvent_);
    if (cursorThread_.joinable()) cursorThread_.join();
    if (newCursorEvent_ != nullptr) {
        CloseHandle(newCursorEvent_);
        newCursorEvent_ = nullptr;
    }
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    monitor_ = nullptr;
}

bool HardwareCursorChannel::copySoftwareOverlay(DriverCursorOverlay& out,
                                                uint32_t& inOutShapeGen) const noexcept {
    if (!overlayState_) return false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = overlayState_->seq.load(std::memory_order_acquire);
        if ((s1 & 1ULL) != 0ULL) continue;
        const DriverCursorOverlay& src = overlayState_->slot;
        DriverCursorOverlay& scratch = overlayState_->readerScratch;
        scratch.visible = src.visible;
        scratch.kind = src.kind;
        scratch.x = src.x;
        scratch.y = src.y;
        scratch.width = src.width;
        scratch.height = src.height;
        scratch.pitch = src.pitch;
        scratch.shapeGen = src.shapeGen;
        scratch.shapeLen = src.shapeLen;
        const bool copyShape = (inOutShapeGen != scratch.shapeGen);
        if (copyShape && scratch.shapeLen > 0U && scratch.shapeLen <= scratch.shapeBytes.size()) {
            std::memcpy(scratch.shapeBytes.data(), src.shapeBytes.data(), scratch.shapeLen);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = overlayState_->seq.load(std::memory_order_relaxed);
        if (s1 == s2) {
            out.visible = scratch.visible;
            out.kind = scratch.kind;
            out.x = scratch.x;
            out.y = scratch.y;
            out.width = scratch.width;
            out.height = scratch.height;
            out.pitch = scratch.pitch;
            out.shapeGen = scratch.shapeGen;
            out.shapeLen = scratch.shapeLen;
            if (copyShape && scratch.shapeLen > 0U && scratch.shapeLen <= out.shapeBytes.size()) {
                std::memcpy(out.shapeBytes.data(), scratch.shapeBytes.data(), scratch.shapeLen);
            }
            if (copyShape) inOutShapeGen = out.shapeGen;
            return copyShape;
        }
    }
    return false;
}

void HardwareCursorChannel::cursorLoop() {
    uint32_t lastShapeId = 0U;
    uint32_t shapeGen = 0U;

    const HANDLE handles[2] = {stopEvent_, newCursorEvent_};
    while (running_.load(std::memory_order_acquire)) {
        const DWORD wait = WaitForMultipleObjects(2U, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || !running_.load(std::memory_order_acquire)) break;
        if (wait != WAIT_OBJECT_0 + 1U) continue;

        IDARG_IN_QUERY_HWCURSOR queryIn{};
        queryIn.LastShapeId = lastShapeId;
        queryIn.ShapeBufferSizeInBytes = static_cast<UINT>(queryShapeBuf_.size());
        queryIn.pShapeBuffer = queryShapeBuf_.data();

        IDARG_OUT_QUERY_HWCURSOR3 queryOut{};
        const NTSTATUS st = IddCxMonitorQueryHardwareCursor3(monitor_, &queryIn, &queryOut);
        if (!NT_SUCCESS(st)) continue;

        const bool shapeUpdated = queryOut.IsCursorShapeUpdated != FALSE;
        size_t copyBytes = 0U;
        if (shapeUpdated) {
            lastShapeId = queryOut.CursorShapeInfo.ShapeId;
            ++shapeGen;
            copyBytes = std::min<size_t>(static_cast<size_t>(queryOut.CursorShapeInfo.Pitch) *
                                             static_cast<size_t>(queryOut.CursorShapeInfo.Height),
                                         queryShapeBuf_.size());
        }

        const auto kind = mapCursorType(queryOut.CursorShapeInfo.CursorType);
        if (separateChannel_.load(std::memory_order_acquire)) {
            if (ctx_ != nullptr && ctx_->bridge && ctx_->bridge->attached()) {
                satellite::screen::VDisplayCursorSnapshot snap{};
                snap.shapeGen = shapeGen;
                snap.visible = queryOut.IsCursorVisible != FALSE;
                snap.kind = static_cast<uint8_t>(kind);
                snap.hotspotX = static_cast<uint16_t>(queryOut.CursorShapeInfo.XHot);
                snap.hotspotY = static_cast<uint16_t>(queryOut.CursorShapeInfo.YHot);
                snap.x = queryOut.X;
                snap.y = queryOut.Y;
                snap.width = queryOut.CursorShapeInfo.Width;
                snap.height = queryOut.CursorShapeInfo.Height;
                snap.pitch = queryOut.CursorShapeInfo.Pitch;
                snap.shapeBytes = static_cast<uint32_t>(copyBytes);
                ctx_->bridge->publishCursor(
                    snap, std::span<const uint8_t>(queryShapeBuf_.data(), copyBytes));
            }
            continue;
        }

        // Software overlay path: lock-free seqlock update into fixed-size pre-allocated
        // buffer (zero mutexes, zero heap allocations), then wake SwapChainProcessor via
        // DeviceContext::cursorDirtyEvent without touching ctx_->swapChain.
        if (overlayState_) {
            const uint64_t seq = overlayState_->seq.load(std::memory_order_relaxed);
            overlayState_->seq.store(seq + 1ULL, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            DriverCursorOverlay& dst = overlayState_->slot;
            dst.visible = queryOut.IsCursorVisible != FALSE;
            dst.x = queryOut.X;
            dst.y = queryOut.Y;
            if (shapeUpdated) {
                dst.kind = kind;
                dst.width = queryOut.CursorShapeInfo.Width;
                dst.height = queryOut.CursorShapeInfo.Height;
                dst.pitch = queryOut.CursorShapeInfo.Pitch;
                dst.shapeGen = shapeGen;
                dst.shapeLen =
                    static_cast<uint32_t>(std::min<size_t>(copyBytes, dst.shapeBytes.size()));
                if (dst.shapeLen > 0U) {
                    std::memcpy(dst.shapeBytes.data(), queryShapeBuf_.data(), dst.shapeLen);
                }
            }
            overlayState_->seq.store(seq + 2ULL, std::memory_order_release);
        }
        if (cursorDirtyEvent_ != nullptr) { SetEvent(cursorDirtyEvent_); }
    }
}

} // namespace satellite::vdisplay
