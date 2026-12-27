// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hidmaestro_wire.h"

#include <atomic>
#include <cstring>

namespace satellite {
namespace hidmaestro {

namespace {

uint32_t loadAtomicU32(const uint8_t* p, std::memory_order order) noexcept {
    if ((reinterpret_cast<uintptr_t>(p) & (alignof(uint32_t) - 1U)) == 0U) {
        return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(p)))
            .load(order);
    }
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    std::atomic_thread_fence(std::memory_order_acquire);
    return v;
}

void storeAtomicU32(uint8_t* p, uint32_t v, std::memory_order order) noexcept {
    if ((reinterpret_cast<uintptr_t>(p) & (alignof(uint32_t) - 1U)) == 0U) {
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p)).store(v, order);
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(p, &v, sizeof(v));
}

uint16_t loadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void storeU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }

// Single-writer seqlock: bump to odd, write the payload, bump to even. A
// reader sampling mid-write sees an odd or changed counter and retries.
void beginWrite(uint8_t* section, uint32_t seq) {
    storeAtomicU32(section + INPUT_SEQNO_OFFSET, seq + 1U, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
}

void endWrite(uint8_t* section, uint32_t seq) {
    storeAtomicU32(section + INPUT_SEQNO_OFFSET, seq + 2U, std::memory_order_release);
}

} // namespace

uint32_t readSeqNo(const uint8_t* section) {
    return loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_acquire);
}

bool writeInputFrame(uint8_t* section, const uint8_t* report, uint16_t reportLen,
                     const uint8_t* gip) {
    if (reportLen > INPUT_DATA_CAPACITY) return false;

    const uint32_t seq = loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_relaxed);
    beginWrite(section, seq);

    storeU32(section + INPUT_DATASIZE_OFFSET, reportLen);
    if (reportLen > 0) std::memcpy(section + INPUT_DATA_OFFSET, report, reportLen);
    if (gip != nullptr) std::memcpy(section + INPUT_GIP_OFFSET, gip, INPUT_GIP_LENGTH);
    storeU32(section + INPUT_EXT_SIZE_OFFSET, 0);

    endWrite(section, seq);
    return true;
}

bool writeExtendedInputFrame(uint8_t* section, const uint8_t* report, uint16_t reportLen) {
    if (reportLen > INPUT_EXT_DATA_CAPACITY) return false;

    const uint32_t seq = loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_relaxed);
    beginWrite(section, seq);

    storeU32(section + INPUT_EXT_SIZE_OFFSET, reportLen);
    if (reportLen > 0) std::memcpy(section + INPUT_EXT_DATA_OFFSET, report, reportLen);

    endWrite(section, seq);
    return true;
}

bool readNextOutputPacket(const uint8_t* section, uint32_t& lastSeq, OutputPacket& out) {
    const uint32_t head = loadAtomicU32(section, std::memory_order_acquire);
    if (head == lastSeq) return false;

    uint32_t nextSeq = lastSeq + 1;
    if (head > nextSeq + static_cast<uint32_t>(OUTPUT_RING_SLOTS) - 1) {
        nextSeq = head - static_cast<uint32_t>(OUTPUT_RING_SLOTS) + 1;
    }

    const size_t slotBase =
        OUTPUT_HEADER_SIZE +
        static_cast<size_t>((nextSeq - 1) % OUTPUT_RING_SLOTS) * OUTPUT_SLOT_SIZE;
    const uint8_t* slot = section + slotBase;

    for (int retries = 0; retries < 4; ++retries) {
        const uint32_t seqBefore =
            loadAtomicU32(slot + OUTPUT_SLOT_SEQNO_OFFSET, std::memory_order_acquire);
        if (seqBefore != nextSeq) return false;

        out.source = slot[OUTPUT_SLOT_SOURCE_OFFSET];
        out.reportId = slot[OUTPUT_SLOT_REPORT_ID_OFFSET];
        uint16_t sz = loadU16(slot + OUTPUT_SLOT_SIZE_OFFSET);
        if (sz > OUTPUT_SLOT_DATA_CAPACITY) sz = OUTPUT_SLOT_DATA_CAPACITY;
        out.size = sz;
        if (sz > 0) std::memcpy(out.data, slot + OUTPUT_SLOT_DATA_OFFSET, sz);

        std::atomic_thread_fence(std::memory_order_acquire);
        if (loadAtomicU32(slot + OUTPUT_SLOT_SEQNO_OFFSET, std::memory_order_acquire) ==
            seqBefore) {
            lastSeq = nextSeq;
            return true;
        }
    }
    return false;
}

} // namespace hidmaestro
} // namespace satellite
