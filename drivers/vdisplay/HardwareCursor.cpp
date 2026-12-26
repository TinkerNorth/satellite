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

HardwareCursorChannel::HardwareCursorChannel(DeviceContext* ctx,
                                             OnCursorDirtyCallback onDirty) noexcept
    : ctx_(ctx), onDirty_(std::move(onDirty)) {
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

    const NTSTATUS status = IddCxMonitorSetupHardwareCursor2(monitor_, &setupIn);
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
                                                uint32_t& inOutShapeGen) const {
    std::lock_guard<std::mutex> lock(overlayMtx_);
    out.visible = overlay_.visible;
    out.kind = overlay_.kind;
    out.x = overlay_.x;
    out.y = overlay_.y;
    out.width = overlay_.width;
    out.height = overlay_.height;
    out.pitch = overlay_.pitch;
    out.shapeGen = overlay_.shapeGen;
    if (inOutShapeGen != overlay_.shapeGen) {
        out.shapeBytes = overlay_.shapeBytes;
        inOutShapeGen = overlay_.shapeGen;
        return true;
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

        const auto kind = mapCursorType(queryOut.CursorShapeInfo.Type);
        {
            std::lock_guard<std::mutex> lock(overlayMtx_);
            overlay_.visible = queryOut.IsCursorVisible != FALSE;
            overlay_.x = queryOut.X;
            overlay_.y = queryOut.Y;
            if (shapeUpdated) {
                overlay_.kind = kind;
                overlay_.width = queryOut.CursorShapeInfo.Width;
                overlay_.height = queryOut.CursorShapeInfo.Height;
                overlay_.pitch = queryOut.CursorShapeInfo.Pitch;
                overlay_.shapeGen = shapeGen;
                overlay_.shapeBytes.assign(queryShapeBuf_.begin(),
                                           queryShapeBuf_.begin() +
                                               static_cast<ptrdiff_t>(copyBytes));
            }
        }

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
        } else if (onDirty_) {
            onDirty_();
        }
    }
}

} // namespace satellite::vdisplay
