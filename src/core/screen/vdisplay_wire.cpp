// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_wire.h"

#include <algorithm>
#include <cstring>

namespace satellite::screen {

namespace {

bool isPowerOfTwo(uint32_t v) noexcept { return v >= 2U && (v & (v - 1U)) == 0U; }

size_t slotOffset(uint32_t slotStrideBytes, uint64_t pos, uint32_t slotCount) noexcept {
    const uint64_t idx = pos & (static_cast<uint64_t>(slotCount) - 1ULL);
    return sizeof(VDisplayAuRingHeader) + static_cast<size_t>(idx) * slotStrideBytes;
}

} // namespace

void initControlBlock(VDisplayControlBlock& block, const uint32_t driverVersion[4],
                      uint32_t capabilitiesMask) noexcept {
    block.version = {};
    block.version.magic = VDISPLAY_CONTROL_MAGIC;
    block.version.protocolVersion = VDISPLAY_PROTOCOL_VERSION;
    if (driverVersion != nullptr) {
        for (size_t i = 0U; i < 4U; ++i) block.version.driverVersion[i] = driverVersion[i];
    }
    block.version.capabilitiesMask = capabilitiesMask;
    block.order.seqNo.store(0U, std::memory_order_relaxed);
    block.order.orderId = 0U;
    block.order.kind = 0U;
    block.order.codec = 0U;
    block.order.hdr10 = 0U;
    block.order.cursorSeparate = 0U;
    block.order.frame = 0U;
    block.order.refFrame = 0U;
    block.order.targetBytes = 0U;
    block.order.maxBytes = 0U;
    block.order.bitsPerSecond = 0ULL;
    block.order.encodeWidth = 0U;
    block.order.encodeHeight = 0U;
    block.order.encodeFps = 0U;
    block.order.pad0 = 0U;
    block.order.hostHeartbeatUs = 0ULL;
    block.status.seqNo.store(0U, std::memory_order_relaxed);
    block.status.state = VDISPLAY_STATE_IDLE;
    block.status.activeWidth = 0U;
    block.status.activeHeight = 0U;
    block.status.activeRefreshHz = 0U;
    block.status.activeColorSpace = 0U;
    block.status.activeEncoder = 0U;
    block.status.bypassActive = 0U;
    block.status.realtimeGpuPrio = 0U;
    block.status.lastCaptureWaitUs = 0U;
    block.status.lastEncodeUs = 0U;
    block.status.lastErrorCode = 0;
    block.status.lastErrorStage = 0U;
    std::memset(block.status.pad0, 0, sizeof(block.status.pad0));
    block.status.driverHeartbeatUs = 0ULL;
    block.status.qpcFrequency = 0ULL;
    block.surfaceSeq.store(0ULL, std::memory_order_relaxed);
    std::memset(block.surfaceSeqPad, 0, sizeof(block.surfaceSeqPad));
    std::memset(block.reserved, 0, sizeof(block.reserved));
}

bool validateControlBlock(const VDisplayControlBlock& block) noexcept {
    return block.version.magic == VDISPLAY_CONTROL_MAGIC &&
           block.version.protocolVersion == VDISPLAY_PROTOCOL_VERSION;
}

void writeOrderMailbox(VDisplayOrderMailbox& mailbox, const VDisplayOrderSnapshot& order) noexcept {
    const uint32_t seq = mailbox.seqNo.load(std::memory_order_relaxed);
    mailbox.seqNo.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    mailbox.orderId = order.orderId;
    mailbox.kind = order.kind;
    mailbox.codec = order.codec;
    mailbox.hdr10 = order.hdr10;
    mailbox.cursorSeparate = order.cursorSeparate;
    mailbox.frame = order.frame;
    mailbox.refFrame = order.refFrame;
    mailbox.targetBytes = order.targetBytes;
    mailbox.maxBytes = order.maxBytes;
    mailbox.bitsPerSecond = order.bitsPerSecond;
    mailbox.encodeWidth = order.encodeWidth;
    mailbox.encodeHeight = order.encodeHeight;
    mailbox.encodeFps = order.encodeFps;
    mailbox.hostHeartbeatUs = order.hostHeartbeatUs;

    mailbox.seqNo.store(seq + 2U, std::memory_order_release);
}

bool readOrderMailbox(const VDisplayOrderMailbox& mailbox, VDisplayOrderSnapshot& out,
                      uint32_t maxAttempts) noexcept {
    for (uint32_t attempt = 0U; attempt < maxAttempts; ++attempt) {
        const uint32_t before = mailbox.seqNo.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) continue;

        VDisplayOrderSnapshot snap{};
        snap.orderId = mailbox.orderId;
        snap.kind = mailbox.kind;
        snap.codec = mailbox.codec;
        snap.hdr10 = mailbox.hdr10;
        snap.cursorSeparate = mailbox.cursorSeparate;
        snap.frame = mailbox.frame;
        snap.refFrame = mailbox.refFrame;
        snap.targetBytes = mailbox.targetBytes;
        snap.maxBytes = mailbox.maxBytes;
        snap.bitsPerSecond = mailbox.bitsPerSecond;
        snap.encodeWidth = mailbox.encodeWidth;
        snap.encodeHeight = mailbox.encodeHeight;
        snap.encodeFps = mailbox.encodeFps;
        snap.hostHeartbeatUs = mailbox.hostHeartbeatUs;

        std::atomic_thread_fence(std::memory_order_acquire);
        if (mailbox.seqNo.load(std::memory_order_relaxed) == before) {
            out = snap;
            return true;
        }
    }
    return false;
}

void writeDriverStatus(VDisplayDriverStatus& status, const VDisplayStatusSnapshot& snap) noexcept {
    const uint32_t seq = status.seqNo.load(std::memory_order_relaxed);
    status.seqNo.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    status.state = snap.state;
    status.activeWidth = snap.activeWidth;
    status.activeHeight = snap.activeHeight;
    status.activeRefreshHz = snap.activeRefreshHz;
    status.activeColorSpace = snap.activeColorSpace;
    status.activeEncoder = snap.activeEncoder;
    status.bypassActive = snap.bypassActive;
    status.realtimeGpuPrio = snap.realtimeGpuPrio;
    status.lastCaptureWaitUs = snap.lastCaptureWaitUs;
    status.lastEncodeUs = snap.lastEncodeUs;
    status.lastErrorCode = snap.lastErrorCode;
    status.lastErrorStage = snap.lastErrorStage;
    status.driverHeartbeatUs = snap.driverHeartbeatUs;
    status.qpcFrequency = snap.qpcFrequency;

    status.seqNo.store(seq + 2U, std::memory_order_release);
}

bool readDriverStatus(const VDisplayDriverStatus& status, VDisplayStatusSnapshot& out,
                      uint32_t maxAttempts) noexcept {
    for (uint32_t attempt = 0U; attempt < maxAttempts; ++attempt) {
        const uint32_t before = status.seqNo.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) continue;

        VDisplayStatusSnapshot snap{};
        snap.state = status.state;
        snap.activeWidth = status.activeWidth;
        snap.activeHeight = status.activeHeight;
        snap.activeRefreshHz = status.activeRefreshHz;
        snap.activeColorSpace = status.activeColorSpace;
        snap.activeEncoder = status.activeEncoder;
        snap.bypassActive = status.bypassActive;
        snap.realtimeGpuPrio = status.realtimeGpuPrio;
        snap.lastCaptureWaitUs = status.lastCaptureWaitUs;
        snap.lastEncodeUs = status.lastEncodeUs;
        snap.lastErrorCode = status.lastErrorCode;
        snap.lastErrorStage = status.lastErrorStage;
        snap.driverHeartbeatUs = status.driverHeartbeatUs;
        snap.qpcFrequency = status.qpcFrequency;

        std::atomic_thread_fence(std::memory_order_acquire);
        if (status.seqNo.load(std::memory_order_relaxed) == before) {
            out = snap;
            return true;
        }
    }
    return false;
}

size_t vdisplayAuRingBytes(uint32_t slotCount, uint32_t slotPayloadBytes) noexcept {
    const size_t stride = sizeof(VDisplayAuSlotHeader) + static_cast<size_t>(slotPayloadBytes);
    return sizeof(VDisplayAuRingHeader) + static_cast<size_t>(slotCount) * stride;
}

bool initAuRing(std::span<uint8_t> memory, uint32_t slotCount, uint32_t slotPayloadBytes) noexcept {
    if (!isPowerOfTwo(slotCount) || slotPayloadBytes == 0U) return false;
    const size_t needed = vdisplayAuRingBytes(slotCount, slotPayloadBytes);
    if (memory.size() < needed) return false;

    std::memset(memory.data(), 0, sizeof(VDisplayAuRingHeader));
    auto* const hdr = reinterpret_cast<VDisplayAuRingHeader*>(memory.data());
    hdr->magic = VDISPLAY_AU_RING_MAGIC;
    hdr->slotCount = slotCount;
    hdr->slotPayloadBytes = slotPayloadBytes;
    hdr->slotStrideBytes = static_cast<uint32_t>(sizeof(VDisplayAuSlotHeader) + slotPayloadBytes);
    hdr->writePos.store(0ULL, std::memory_order_relaxed);
    hdr->readPos.store(0ULL, std::memory_order_relaxed);
    hdr->overflowDrops.store(0ULL, std::memory_order_release);
    return true;
}

bool validateAuRing(std::span<const uint8_t> memory) noexcept {
    if (memory.size() < sizeof(VDisplayAuRingHeader)) return false;
    const auto* const hdr = reinterpret_cast<const VDisplayAuRingHeader*>(memory.data());
    if (hdr->magic != VDISPLAY_AU_RING_MAGIC || !isPowerOfTwo(hdr->slotCount) ||
        hdr->slotPayloadBytes == 0U) {
        return false;
    }
    const uint64_t expectedStride =
        static_cast<uint64_t>(sizeof(VDisplayAuSlotHeader)) + hdr->slotPayloadBytes;
    if (hdr->slotStrideBytes != expectedStride) return false;
    return memory.size() >= vdisplayAuRingBytes(hdr->slotCount, hdr->slotPayloadBytes);
}

bool pushAuRing(std::span<uint8_t> ringMemory, const VDisplayAuSlotHeader& header,
                std::span<const uint8_t> payload) noexcept {
    if (!validateAuRing(ringMemory)) return false;
    auto* const hdr = reinterpret_cast<VDisplayAuRingHeader*>(ringMemory.data());
    if (payload.size() > hdr->slotPayloadBytes) return false;

    const uint64_t write = hdr->writePos.load(std::memory_order_relaxed);
    const uint64_t read = hdr->readPos.load(std::memory_order_acquire);
    if (write - read >= hdr->slotCount) {
        hdr->overflowDrops.fetch_add(1ULL, std::memory_order_relaxed);
        return false;
    }

    const size_t offset = slotOffset(hdr->slotStrideBytes, write, hdr->slotCount);
    uint8_t* const slotPtr = ringMemory.data() + offset;
    VDisplayAuSlotHeader stamped = header;
    stamped.payloadBytes = static_cast<uint32_t>(payload.size());
    std::memcpy(slotPtr, &stamped, sizeof(VDisplayAuSlotHeader));
    if (!payload.empty()) {
        std::memcpy(slotPtr + sizeof(VDisplayAuSlotHeader), payload.data(), payload.size());
    }

    hdr->writePos.store(write + 1ULL, std::memory_order_release);
    return true;
}

bool popAuRing(std::span<uint8_t> ringMemory, VDisplayAuSlotHeader& outHeader,
               std::span<uint8_t> outPayload, size_t& outBytes) noexcept {
    outBytes = 0U;
    if (!validateAuRing(ringMemory)) return false;
    auto* const hdr = reinterpret_cast<VDisplayAuRingHeader*>(ringMemory.data());

    const uint64_t read = hdr->readPos.load(std::memory_order_relaxed);
    const uint64_t write = hdr->writePos.load(std::memory_order_acquire);
    if (write == read) return false;

    const size_t offset = slotOffset(hdr->slotStrideBytes, read, hdr->slotCount);
    const uint8_t* const slotPtr = ringMemory.data() + offset;
    VDisplayAuSlotHeader copied{};
    std::memcpy(&copied, slotPtr, sizeof(VDisplayAuSlotHeader));
    if (copied.payloadBytes > hdr->slotPayloadBytes || copied.payloadBytes > outPayload.size()) {
        // Drop corrupt/oversized slot cleanly rather than wedging the ring.
        hdr->readPos.store(read + 1ULL, std::memory_order_release);
        return false;
    }
    if (copied.payloadBytes > 0U) {
        std::memcpy(outPayload.data(), slotPtr + sizeof(VDisplayAuSlotHeader), copied.payloadBytes);
    }
    outHeader = copied;
    outBytes = copied.payloadBytes;
    hdr->readPos.store(read + 1ULL, std::memory_order_release);
    return true;
}

bool writeCursorSection(std::span<uint8_t> section, const VDisplayCursorSnapshot& meta,
                        std::span<const uint8_t> shapeBytes) noexcept {
    if (section.size() < sizeof(VDisplayCursorHeader) + shapeBytes.size()) return false;
    if (shapeBytes.size() > VDISPLAY_CURSOR_MAX_SHAPE_BYTES) return false;

    auto* const hdr = reinterpret_cast<VDisplayCursorHeader*>(section.data());
    const uint32_t seq = hdr->seqNo.load(std::memory_order_relaxed);
    hdr->seqNo.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    hdr->shapeGen = meta.shapeGen;
    hdr->visible = meta.visible ? 1U : 0U;
    hdr->kind = meta.kind;
    hdr->hotspotX = meta.hotspotX;
    hdr->hotspotY = meta.hotspotY;
    hdr->x = meta.x;
    hdr->y = meta.y;
    hdr->width = meta.width;
    hdr->height = meta.height;
    hdr->pitch = meta.pitch;
    hdr->shapeBytes = static_cast<uint32_t>(shapeBytes.size());
    if (!shapeBytes.empty()) {
        std::memcpy(section.data() + sizeof(VDisplayCursorHeader), shapeBytes.data(),
                    shapeBytes.size());
    }

    hdr->seqNo.store(seq + 2U, std::memory_order_release);
    return true;
}

bool readCursorSection(std::span<const uint8_t> section, VDisplayCursorSnapshot& outMeta,
                       std::span<uint8_t> outShapeBuffer, uint32_t maxAttempts) noexcept {
    if (section.size() < sizeof(VDisplayCursorHeader)) return false;
    const auto* const hdr = reinterpret_cast<const VDisplayCursorHeader*>(section.data());
    for (uint32_t attempt = 0U; attempt < maxAttempts; ++attempt) {
        const uint32_t before = hdr->seqNo.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) continue;

        VDisplayCursorSnapshot meta{};
        meta.shapeGen = hdr->shapeGen;
        meta.visible = hdr->visible != 0U;
        meta.kind = hdr->kind;
        meta.hotspotX = hdr->hotspotX;
        meta.hotspotY = hdr->hotspotY;
        meta.x = hdr->x;
        meta.y = hdr->y;
        meta.width = hdr->width;
        meta.height = hdr->height;
        meta.pitch = hdr->pitch;
        meta.shapeBytes = hdr->shapeBytes;

        const bool shapeValid = meta.shapeBytes <= VDISPLAY_CURSOR_MAX_SHAPE_BYTES &&
                                sizeof(VDisplayCursorHeader) + meta.shapeBytes <= section.size() &&
                                meta.shapeBytes <= outShapeBuffer.size();
        if (shapeValid && meta.shapeBytes > 0U) {
            std::memcpy(outShapeBuffer.data(), section.data() + sizeof(VDisplayCursorHeader),
                        meta.shapeBytes);
        }

        std::atomic_thread_fence(std::memory_order_acquire);
        if (hdr->seqNo.load(std::memory_order_relaxed) == before) {
            if (!shapeValid) return false;
            outMeta = meta;
            return true;
        }
    }
    return false;
}

uint64_t qpcDeltaToUs(uint64_t qpcNow, uint64_t qpcThen, uint64_t qpcFrequency) noexcept {
    if (qpcFrequency == 0ULL || qpcNow <= qpcThen) return 0ULL;
    const uint64_t delta = qpcNow - qpcThen;
    const uint64_t wholeSec = delta / qpcFrequency;
    const uint64_t remTicks = delta % qpcFrequency;
    return wholeSec * 1'000'000ULL + (remTicks * 1'000'000ULL) / qpcFrequency;
}

} // namespace satellite::screen
