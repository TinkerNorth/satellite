// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hidmaestro_wire.h"

#include <atomic>
#include <cstring>

namespace satellite {
namespace hidmaestro {

namespace {

bool isAligned4(const void* p) noexcept {
    return (reinterpret_cast<uintptr_t>(p) & (alignof(uint32_t) - 1U)) == 0U;
}

uint32_t loadAtomicU32(const uint8_t* p, std::memory_order order) noexcept {
    if (isAligned4(p)) {
        return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(p)))
            .load(order);
    }
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    std::atomic_thread_fence(std::memory_order_acquire);
    return v;
}

void storeAtomicU32(uint8_t* p, uint32_t v, std::memory_order order) noexcept {
    if (isAligned4(p)) {
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p)).store(v, order);
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(p, &v, sizeof(v));
}

int32_t loadAtomicI32(const uint8_t* p, std::memory_order order) noexcept {
    return std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(const_cast<uint8_t*>(p)))
        .load(order);
}

int32_t exchangeAtomicI32(uint8_t* p, int32_t desired) noexcept {
    return std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
        .exchange(desired, std::memory_order_seq_cst);
}

bool casAtomicI32(uint8_t* p, int32_t& expected, int32_t desired) noexcept {
    return std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
        .compare_exchange_strong(expected, desired, std::memory_order_seq_cst,
                                 std::memory_order_acquire);
}

uint16_t loadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void storeU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }

// Normalize a counter read from the input section to an even baseline before
// beginning a write (recovers cleanly if a prior crashed writer left an odd
// sequence number behind).
uint32_t evenBaseline(uint32_t seq) noexcept { return (seq & 1U) != 0U ? (seq + 1U) : seq; }

// Single-writer seqlock: bump to odd, write the payload, bump to even. A
// reader sampling mid-write sees an odd or changed counter and retries.
void beginWrite(uint8_t* section, uint32_t seq) noexcept {
    storeAtomicU32(section + INPUT_SEQNO_OFFSET, seq + 1U, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
}

// NextEvenSeq: never publish 0 (0 means "no frame written" in both the driver
// and InputHandoff), so wrap 0xFFFFFFFE -> 2.
uint32_t endWrite(uint8_t* section, uint32_t seq) noexcept {
    uint32_t next = seq + 2U;
    if (next == 0U) next = 2U;
    storeAtomicU32(section + INPUT_SEQNO_OFFSET, next, std::memory_order_release);
    return next;
}

} // namespace

uint32_t readSeqNo(const uint8_t* section) {
    return loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_acquire);
}

bool writeInputFrame(uint8_t* section, const uint8_t* report, uint16_t reportLen,
                     const uint8_t* gip, uint32_t* outSeqNo) {
    if (reportLen > INPUT_DATA_CAPACITY) return false;

    const uint32_t seq =
        evenBaseline(loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_relaxed));
    beginWrite(section, seq);

    storeU32(section + INPUT_DATASIZE_OFFSET, reportLen);
    if (reportLen > 0) std::memcpy(section + INPUT_DATA_OFFSET, report, reportLen);
    if (gip != nullptr) std::memcpy(section + INPUT_GIP_OFFSET, gip, INPUT_GIP_LENGTH);
    storeU32(section + INPUT_EXT_SIZE_OFFSET, 0);

    const uint32_t published = endWrite(section, seq);
    if (outSeqNo != nullptr) *outSeqNo = published;
    return true;
}

bool writeExtendedInputFrame(uint8_t* section, const uint8_t* report, uint16_t reportLen,
                             uint32_t* outSeqNo) {
    if (reportLen > INPUT_EXT_DATA_CAPACITY) return false;

    const uint32_t seq =
        evenBaseline(loadAtomicU32(section + INPUT_SEQNO_OFFSET, std::memory_order_relaxed));
    beginWrite(section, seq);

    storeU32(section + INPUT_EXT_SIZE_OFFSET, reportLen);
    if (reportLen > 0) std::memcpy(section + INPUT_EXT_DATA_OFFSET, report, reportLen);

    const uint32_t published = endWrite(section, seq);
    if (outSeqNo != nullptr) *outSeqNo = published;
    return true;
}

bool isValidSignalSection(const uint8_t* section) noexcept {
    if (section == nullptr || !isAligned4(section)) return false;
    return loadAtomicI32(section + SIGNAL_OFFSET_LAYOUT, std::memory_order_acquire) ==
           SIGNAL_LAYOUT;
}

SignalDecision evaluateSignalGate(uint8_t* signalView, uint32_t seqNo, bool hasInputEvent,
                                  bool hasCompanionEvent) noexcept {
    if (!hasInputEvent && !hasCompanionEvent) return {false, false};
    if (signalView == nullptr || !isAligned4(signalView) || seqNo == 0U || (seqNo & 1U) != 0U) {
        return {hasInputEvent, hasCompanionEvent};
    }

    bool ringInput = hasInputEvent;
    bool ringCompanion = hasCompanionEvent;
    const uint32_t driverCaps =
        loadAtomicU32(signalView + SIGNAL_OFFSET_DRIVER_CAPS, std::memory_order_acquire);
    if (ringInput && (driverCaps & SIGNAL_CAP_INPUT_WAITERS) != 0U) {
        const auto finalSeq = static_cast<int32_t>(seqNo);
        int32_t owed =
            loadAtomicI32(signalView + SIGNAL_OFFSET_INPUT_HANDOFF, std::memory_order_acquire);
        if (owed != 0 && (static_cast<uint32_t>(owed) & 1U) == 0U &&
            casAtomicI32(signalView + SIGNAL_OFFSET_INPUT_HANDOFF, owed, finalSeq)) {
            ringInput = false;
        } else if (loadAtomicI32(signalView + SIGNAL_OFFSET_INPUT_WAITERS,
                                 std::memory_order_acquire) != 0) {
            if (ringCompanion) { std::atomic_thread_fence(std::memory_order_seq_cst); }
        } else {
            const auto provisional = static_cast<int32_t>(seqNo | 1U);
            static_cast<void>(
                exchangeAtomicI32(signalView + SIGNAL_OFFSET_INPUT_HANDOFF, provisional));
            const bool kept =
                ((loadAtomicU32(signalView + SIGNAL_OFFSET_DRIVER_CAPS, std::memory_order_acquire) &
                  SIGNAL_CAP_INPUT_WAITERS) != 0U) &&
                (loadAtomicI32(signalView + SIGNAL_OFFSET_INPUT_WAITERS,
                               std::memory_order_acquire) == 0);
            if (kept) {
                int32_t expected = provisional;
                if (casAtomicI32(signalView + SIGNAL_OFFSET_INPUT_HANDOFF, expected, finalSeq)) {
                    ringInput = false;
                }
            } else {
                int32_t expected = provisional;
                static_cast<void>(
                    casAtomicI32(signalView + SIGNAL_OFFSET_INPUT_HANDOFF, expected, 0));
            }
        }
    } else {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    if (ringCompanion &&
        ((loadAtomicU32(signalView + SIGNAL_OFFSET_COMPANION_CAPS, std::memory_order_acquire) &
          SIGNAL_CAP_COMPANION_PARKED) != 0U) &&
        (loadAtomicI32(signalView + SIGNAL_OFFSET_COMPANION_PARKED, std::memory_order_acquire) ==
         0)) {
        ringCompanion = false;
    }
    return {ringInput, ringCompanion};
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
