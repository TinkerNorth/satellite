// SPDX-License-Identifier: LGPL-3.0-or-later

// platform/windows/hidmaestro_wire — the seqlock input-frame writer and
// output-ring reader for the HIDMaestro shared-memory sections. Verifies the
// byte-layout contract with the driver, capacity guards, seqlock progression,
// the legacy<->extended mode switch, the GIP slice, and the ring's cursor /
// lap-skip / torn-slot rules. Pure (no <windows.h>), so it runs on every CI
// platform.
#include "test_util.h"

#include "../src/platform/windows/hidmaestro_provisioner.h" // seam must keep parsing
#include "../src/platform/windows/hidmaestro_wire.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::hidmaestro;

static uint32_t u32at(const uint8_t* sec, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, sec + off, sizeof(v));
    return v;
}

static void storeU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
static void storeU16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }

// Layout must match the driver byte-for-byte; a drift here is a silent wire
// break with the real driver, so pin every offset.
static void test_layout_offsets() {
    TEST("input section offsets match the driver contract");
    EXPECT_EQ(INPUT_SEQNO_OFFSET, (size_t)0);
    EXPECT_EQ(INPUT_DATASIZE_OFFSET, (size_t)4);
    EXPECT_EQ(INPUT_DATA_OFFSET, (size_t)8);
    EXPECT_EQ(INPUT_DATA_CAPACITY, (size_t)256);
    EXPECT_EQ(INPUT_GIP_OFFSET, (size_t)264);
    EXPECT_EQ(INPUT_GIP_LENGTH, (size_t)14);
    EXPECT_EQ(INPUT_EXT_SIZE_OFFSET, (size_t)278);
    EXPECT_EQ(INPUT_EXT_DATA_OFFSET, (size_t)282);
    EXPECT_EQ(INPUT_EXT_DATA_CAPACITY, (size_t)80);
    EXPECT_EQ(INPUT_SECTION_SIZE, (size_t)362);
    // Pure layout arithmetic, so it is pinned at compile time: a section whose
    // regions overlap does not get as far as running the suite.
    static_assert(INPUT_DATA_OFFSET + INPUT_DATA_CAPACITY <= INPUT_GIP_OFFSET,
                  "legacy report data must end before the GIP block");
    static_assert(INPUT_EXT_DATA_OFFSET + INPUT_EXT_DATA_CAPACITY <= INPUT_SECTION_SIZE,
                  "extended report data must fit inside the input section");

    TEST("output ring offsets match the driver contract");
    EXPECT_EQ(OUTPUT_RING_SLOTS, (size_t)64);
    EXPECT_EQ(OUTPUT_HEADER_SIZE, (size_t)8);
    EXPECT_EQ(OUTPUT_SLOT_SIZE, (size_t)264);
    EXPECT_EQ(OUTPUT_SECTION_SIZE, (size_t)16904);
    EXPECT_EQ(OUTPUT_SLOT_SEQNO_OFFSET, (size_t)0);
    EXPECT_EQ(OUTPUT_SLOT_SOURCE_OFFSET, (size_t)4);
    EXPECT_EQ(OUTPUT_SLOT_REPORT_ID_OFFSET, (size_t)5);
    EXPECT_EQ(OUTPUT_SLOT_SIZE_OFFSET, (size_t)6);
    EXPECT_EQ(OUTPUT_SLOT_DATA_OFFSET, (size_t)8);

    TEST("signal gate offsets match the driver contract");
    EXPECT_EQ(SIGNAL_SECTION_SIZE, (size_t)256);
    EXPECT_EQ(SIGNAL_LAYOUT, (int32_t)1);
    EXPECT_EQ(SIGNAL_OFFSET_LAYOUT, (size_t)0);
    EXPECT_EQ(SIGNAL_OFFSET_DRIVER_CAPS, (size_t)4);
    EXPECT_EQ(SIGNAL_OFFSET_COMPANION_CAPS, (size_t)8);
    EXPECT_EQ(SIGNAL_OFFSET_INPUT_WAITERS, (size_t)64);
    EXPECT_EQ(SIGNAL_OFFSET_INPUT_HANDOFF, (size_t)68);
    EXPECT_EQ(SIGNAL_OFFSET_COMPANION_PARKED, (size_t)128);
    EXPECT_EQ(SIGNAL_CAP_INPUT_WAITERS, (uint32_t)1);
    EXPECT_EQ(SIGNAL_CAP_COMPANION_PARKED, (uint32_t)1);
    static_assert(SIGNAL_OFFSET_LAYOUT % alignof(int32_t) == 0);
    static_assert(SIGNAL_OFFSET_DRIVER_CAPS % alignof(uint32_t) == 0);
    static_assert(SIGNAL_OFFSET_COMPANION_CAPS % alignof(uint32_t) == 0);
    static_assert(SIGNAL_OFFSET_INPUT_WAITERS % alignof(int32_t) == 0);
    static_assert(SIGNAL_OFFSET_INPUT_HANDOFF % alignof(int32_t) == 0);
    static_assert(SIGNAL_OFFSET_COMPANION_PARKED % alignof(int32_t) == 0);
    static_assert(SIGNAL_OFFSET_COMPANION_PARKED + sizeof(int32_t) <= SIGNAL_SECTION_SIZE);
}

static void test_legacy_frame_seqlock_and_payload() {
    TEST("writeInputFrame — seqlock 0->2, DataSize + Data set, ExtSize cleared");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    // Pre-stain ExtendedReportSize so we can prove the legacy path clears it.
    std::memset(sec.data() + INPUT_EXT_SIZE_OFFSET, 0xFF, 4);

    const uint8_t report[] = {0x10, 0x20, 0x30, 0x40};
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report)));

    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2); // even = complete
    EXPECT_EQ(u32at(sec.data(), INPUT_DATASIZE_OFFSET), (uint32_t)sizeof(report));
    EXPECT_EQ(std::memcmp(sec.data() + INPUT_DATA_OFFSET, report, sizeof(report)), 0);
    EXPECT_EQ(u32at(sec.data(), INPUT_EXT_SIZE_OFFSET), (uint32_t)0);
}

static void test_gip_slice() {
    TEST("writeInputFrame — GIP slice written when given, untouched when null");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    uint8_t gip[INPUT_GIP_LENGTH];
    for (size_t i = 0; i < INPUT_GIP_LENGTH; i++) gip[i] = static_cast<uint8_t>(0xA0 + i);

    const uint8_t report[] = {1, 2, 3};
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report), gip));
    EXPECT_EQ(std::memcmp(sec.data() + INPUT_GIP_OFFSET, gip, INPUT_GIP_LENGTH), 0);

    // A gip-less frame (non-Xbox profile on the same section) leaves the
    // previous GIP bytes alone — the driver never reads them for such
    // profiles, and skipping the copy is the SDK's own behaviour.
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report)));
    EXPECT_EQ(std::memcmp(sec.data() + INPUT_GIP_OFFSET, gip, INPUT_GIP_LENGTH), 0);
}

static void test_seqlock_advances_each_write() {
    TEST("writeInputFrame — counter advances by 2 per frame, stays even");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    const uint8_t r[] = {1, 2, 3};
    EXPECT(writeInputFrame(sec.data(), r, sizeof(r)));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);
    EXPECT(writeInputFrame(sec.data(), r, sizeof(r)));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)4);
    EXPECT(writeInputFrame(sec.data(), r, sizeof(r)));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)6);
    EXPECT_EQ(readSeqNo(sec.data()) % 2, (uint32_t)0);
}

static void test_legacy_capacity_guard() {
    TEST("writeInputFrame — oversized report rejected, section untouched");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    std::array<uint8_t, INPUT_DATA_CAPACITY + 1> big{};
    EXPECT(!writeInputFrame(sec.data(), big.data(), (uint16_t)big.size()));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)0); // no write happened
    // Exactly at capacity is allowed.
    EXPECT(writeInputFrame(sec.data(), big.data(), (uint16_t)INPUT_DATA_CAPACITY));
    EXPECT_EQ(u32at(sec.data(), INPUT_DATASIZE_OFFSET), (uint32_t)INPUT_DATA_CAPACITY);
}

static void test_extended_frame() {
    TEST("writeExtendedInputFrame — ExtSize + ExtData set, seqlock advances");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    const uint8_t ext[] = {0x31, 0xAA, 0xBB, 0xCC, 0xDD};
    EXPECT(writeExtendedInputFrame(sec.data(), ext, sizeof(ext)));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);
    EXPECT_EQ(u32at(sec.data(), INPUT_EXT_SIZE_OFFSET), (uint32_t)sizeof(ext));
    EXPECT_EQ(std::memcmp(sec.data() + INPUT_EXT_DATA_OFFSET, ext, sizeof(ext)), 0);
}

static void test_extended_capacity_guard() {
    TEST("writeExtendedInputFrame — oversized extended report rejected");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    std::array<uint8_t, INPUT_EXT_DATA_CAPACITY + 1> big{};
    EXPECT(!writeExtendedInputFrame(sec.data(), big.data(), (uint16_t)big.size()));
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)0);
}

// The documented mode-switch bug: an extended arming followed by a legacy frame
// must clear ExtendedReportSize, else the driver reuses stale extended bytes.
static void test_mode_switch_clears_extended() {
    TEST("legacy frame after extended clears ExtendedReportSize");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    const uint8_t ext[] = {0x31, 0x01, 0x02};
    EXPECT(writeExtendedInputFrame(sec.data(), ext, sizeof(ext)));
    EXPECT(u32at(sec.data(), INPUT_EXT_SIZE_OFFSET) > 0);

    const uint8_t legacy[] = {0x05, 0x06};
    EXPECT(writeInputFrame(sec.data(), legacy, sizeof(legacy)));
    EXPECT_EQ(u32at(sec.data(), INPUT_EXT_SIZE_OFFSET), (uint32_t)0);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)4);
}

static void test_zero_length_frame() {
    TEST("writeInputFrame — zero-length report is a valid (empty) frame");
    std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    EXPECT(writeInputFrame(sec.data(), nullptr, 0));
    EXPECT_EQ(u32at(sec.data(), INPUT_DATASIZE_OFFSET), (uint32_t)0);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);
}

static void test_seqno_wrap_and_out_param() {
    TEST("NextEvenSeq wraps 0xFFFFFFFE -> 2 and never publishes 0");
    alignas(4) std::array<uint8_t, INPUT_SECTION_SIZE> sec{};
    const uint8_t report[] = {0x11, 0x22};
    uint32_t seq = 99U;

    EXPECT(writeInputFrame(sec.data(), report, sizeof(report), nullptr, &seq));
    EXPECT_EQ(seq, (uint32_t)2);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);

    storeU32(sec.data() + INPUT_SEQNO_OFFSET, 0xFFFFFFFEU);
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report), nullptr, &seq));
    EXPECT_EQ(seq, (uint32_t)2);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);

    storeU32(sec.data() + INPUT_SEQNO_OFFSET, 0xFFFFFFFEU);
    EXPECT(writeExtendedInputFrame(sec.data(), report, sizeof(report), &seq));
    EXPECT_EQ(seq, (uint32_t)2);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);

    // Recovery from an odd counter left by a crashed prior writer.
    storeU32(sec.data() + INPUT_SEQNO_OFFSET, 0xFFFFFFFFU);
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report), nullptr, &seq));
    EXPECT_EQ(seq, (uint32_t)2);
    EXPECT_EQ(readSeqNo(sec.data()), (uint32_t)2);

    storeU32(sec.data() + INPUT_SEQNO_OFFSET, 1U);
    EXPECT(writeInputFrame(sec.data(), report, sizeof(report), nullptr, &seq));
    EXPECT_EQ(seq, (uint32_t)4);

    // Oversized frame does not overwrite outSeqNo.
    std::array<uint8_t, INPUT_DATA_CAPACITY + 1> big{};
    EXPECT(
        !writeInputFrame(sec.data(), big.data(), static_cast<uint16_t>(big.size()), nullptr, &seq));
    EXPECT_EQ(seq, (uint32_t)4);
}

static int32_t i32at(const uint8_t* sec, size_t off) {
    int32_t v = 0;
    std::memcpy(&v, sec + off, sizeof(v));
    return v;
}

static void storeI32(uint8_t* sec, size_t off, int32_t v) { std::memcpy(sec + off, &v, sizeof(v)); }

static void test_signal_section_validation() {
    TEST("isValidSignalSection — checks non-null, 4-byte alignment, and layout == 1");
    EXPECT(!isValidSignalSection(nullptr));

    alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE + 4> buf{};
    EXPECT(!isValidSignalSection(buf.data())); // layout == 0

    storeI32(buf.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
    EXPECT(isValidSignalSection(buf.data()));

    storeI32(buf.data(), SIGNAL_OFFSET_LAYOUT, 2);
    EXPECT(!isValidSignalSection(buf.data()));

    // Misaligned pointer carrying layout == 1 must be rejected cleanly.
    storeI32(buf.data() + 1, SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
    EXPECT(!isValidSignalSection(buf.data() + 1));
}

static void test_signal_gate_branches() {
    TEST("evaluateSignalGate — fallbacks for no events, null/misaligned view, invalid seqNo");
    {
        const SignalDecision none = evaluateSignalGate(nullptr, 2U, false, false);
        EXPECT(!none.ringInput && !none.ringCompanion);

        const SignalDecision nullView = evaluateSignalGate(nullptr, 2U, true, true);
        EXPECT(nullView.ringInput && nullView.ringCompanion);

        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE + 4> buf{};
        storeI32(buf.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        storeU32(buf.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeU32(buf.data() + SIGNAL_OFFSET_COMPANION_CAPS, SIGNAL_CAP_COMPANION_PARKED);

        const SignalDecision misaligned = evaluateSignalGate(buf.data() + 1, 2U, true, true);
        EXPECT(misaligned.ringInput && misaligned.ringCompanion);

        const SignalDecision zeroSeq = evaluateSignalGate(buf.data(), 0U, true, true);
        EXPECT(zeroSeq.ringInput && zeroSeq.ringCompanion);

        const SignalDecision oddSeq = evaluateSignalGate(buf.data(), 3U, true, true);
        EXPECT(oddSeq.ringInput && oddSeq.ringCompanion);
    }

    TEST("evaluateSignalGate — without driver/companion caps, rings unconditionally");
    {
        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> sig{};
        storeI32(sig.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        const SignalDecision d = evaluateSignalGate(sig.data(), 2U, true, true);
        EXPECT(d.ringInput);
        EXPECT(d.ringCompanion);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 0);
    }

    TEST("evaluateSignalGate — idle driver (InputWaiters==0) hands off and skips SetEvent");
    {
        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> sig{};
        storeI32(sig.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        storeU32(sig.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeU32(sig.data() + SIGNAL_OFFSET_COMPANION_CAPS, SIGNAL_CAP_COMPANION_PARKED);

        const SignalDecision first = evaluateSignalGate(sig.data(), 2U, true, true);
        EXPECT(!first.ringInput);
        EXPECT(!first.ringCompanion);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 2);

        // Coalesces onto owed even handoff even if a worker increments InputWaiters.
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_WAITERS, 1);
        const SignalDecision coalesced = evaluateSignalGate(sig.data(), 4U, true, false);
        EXPECT(!coalesced.ringInput);
        EXPECT(!coalesced.ringCompanion);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 4);
    }

    TEST("evaluateSignalGate — waiting driver (InputWaiters>0, no handoff) rings SetEvent");
    {
        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> sig{};
        storeI32(sig.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        storeU32(sig.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_WAITERS, 1);

        const SignalDecision d = evaluateSignalGate(sig.data(), 6U, true, false);
        EXPECT(d.ringInput);
        EXPECT(!d.ringCompanion);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 0);
    }

    TEST("evaluateSignalGate — stale odd provisional handoff is never coalesced");
    {
        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> sig{};
        storeI32(sig.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        storeU32(sig.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF, 3); // odd provisional from dead writer
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_WAITERS, 1);

        const SignalDecision waiting = evaluateSignalGate(sig.data(), 6U, true, false);
        EXPECT(waiting.ringInput);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 3);

        // When no worker waits, new write replaces the stale provisional with final 8.
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_WAITERS, 0);
        const SignalDecision replaced = evaluateSignalGate(sig.data(), 8U, true, false);
        EXPECT(!replaced.ringInput);
        EXPECT_EQ(i32at(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF), 8);
    }

    TEST("evaluateSignalGate — companion parked count gates companion doorbell");
    {
        alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> sig{};
        storeI32(sig.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
        storeU32(sig.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);
        storeU32(sig.data() + SIGNAL_OFFSET_COMPANION_CAPS, SIGNAL_CAP_COMPANION_PARKED);

        storeI32(sig.data(), SIGNAL_OFFSET_COMPANION_PARKED, 0);
        const SignalDecision noneParked = evaluateSignalGate(sig.data(), 2U, false, true);
        EXPECT(!noneParked.ringInput);
        EXPECT(!noneParked.ringCompanion);

        storeI32(sig.data(), SIGNAL_OFFSET_COMPANION_PARKED, 1);
        const SignalDecision oneParked = evaluateSignalGate(sig.data(), 4U, true, true);
        EXPECT(!oneParked.ringInput);
        EXPECT(oneParked.ringCompanion);

        // Transient -1 (companion pump took request before increment) must still ring.
        storeI32(sig.data(), SIGNAL_OFFSET_COMPANION_PARKED, -1);
        const SignalDecision negParked = evaluateSignalGate(sig.data(), 6U, false, true);
        EXPECT(negParked.ringCompanion);

        // Input waiting + companion not parked: ring input only.
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_HANDOFF, 0);
        storeI32(sig.data(), SIGNAL_OFFSET_INPUT_WAITERS, 1);
        storeI32(sig.data(), SIGNAL_OFFSET_COMPANION_PARKED, 0);
        const SignalDecision inputOnly = evaluateSignalGate(sig.data(), 8U, true, true);
        EXPECT(inputOnly.ringInput);
        EXPECT(!inputOnly.ringCompanion);
    }
}

static void test_signal_gate_multithreaded_stress() {
    TEST("evaluateSignalGate — 50k frames with simulated driver worker: 0 lost wakeups and "
         "deterministic active-burst SetEvent elimination");
    constexpr uint32_t BURST_FRAMES = 2000U;
    constexpr uint32_t TOTAL_FRAMES = 50000U;
    constexpr uint32_t FINAL_SEQ = TOTAL_FRAMES * 2U;

    alignas(4) std::array<uint8_t, INPUT_SECTION_SIZE> inputSec{};
    alignas(4) std::array<uint8_t, SIGNAL_SECTION_SIZE> signalSec{};
    storeI32(signalSec.data(), SIGNAL_OFFSET_LAYOUT, SIGNAL_LAYOUT);
    storeU32(signalSec.data() + SIGNAL_OFFSET_DRIVER_CAPS, SIGNAL_CAP_INPUT_WAITERS);

    // Simulated auto-reset Windows event for the input doorbell.
    std::mutex evMtx;
    std::condition_variable evCv;
    bool evSignaled = false;
    bool stopWorker = false;
    auto setInputEvent = [&] {
        {
            std::lock_guard<std::mutex> lk(evMtx);
            evSignaled = true;
        }
        evCv.notify_one();
    };

    std::atomic<uint32_t> workerObservedSeq{0U};
    std::atomic<bool> workerBadSeq{false};
    std::atomic<uint64_t> workerWakes{0ULL};
    std::atomic<uint64_t> workerHandoffs{0ULL};
    std::atomic<bool> holdWorkerActive{true};
    std::atomic<bool> workerInWork{false};

    // Mirrors HIDMaestro driver/driver.c:2650-2670 verbatim:
    // InterlockedIncrement(InputWaiters) -> TakeHandoff(InputHandoff) ->
    // skip wait on final handoff, else wait on auto-reset input event ->
    // InterlockedDecrement(InputWaiters) -> read section SeqNo.
    std::thread worker([&] {
        auto waiters = std::atomic_ref<int32_t>(
            *reinterpret_cast<int32_t*>(signalSec.data() + SIGNAL_OFFSET_INPUT_WAITERS));
        auto handoff = std::atomic_ref<int32_t>(
            *reinterpret_cast<int32_t*>(signalSec.data() + SIGNAL_OFFSET_INPUT_HANDOFF));

        uint32_t lastSeq = 0U;
        while (true) {
            waiters.fetch_add(1, std::memory_order_seq_cst);
            const auto handed =
                static_cast<uint32_t>(handoff.exchange(0, std::memory_order_seq_cst));
            const bool pending = (handed != 0U) && ((handed & 1U) == 0U);
            if (pending) {
                waiters.fetch_sub(1, std::memory_order_seq_cst);
                workerHandoffs.fetch_add(1ULL, std::memory_order_relaxed);
            } else {
                bool stopped = false;
                {
                    std::unique_lock<std::mutex> lk(evMtx);
                    evCv.wait(lk, [&] { return evSignaled || stopWorker; });
                    if (evSignaled) {
                        evSignaled = false;
                    } else {
                        stopped = true;
                    }
                }
                waiters.fetch_sub(1, std::memory_order_seq_cst);
                if (stopped) break;
                workerWakes.fetch_add(1ULL, std::memory_order_relaxed);
            }

            // Sample stable even SeqNo (spin briefly if producer is mid-write).
            uint32_t seen = readSeqNo(inputSec.data());
            while ((seen & 1U) != 0U) {
                std::this_thread::yield();
                seen = readSeqNo(inputSec.data());
            }
            if (seen < lastSeq) { workerBadSeq.store(true, std::memory_order_release); }
            if (seen > lastSeq) {
                lastSeq = seen;
                workerObservedSeq.store(lastSeq, std::memory_order_release);
            }
            if (holdWorkerActive.load(std::memory_order_acquire)) {
                workerInWork.store(true, std::memory_order_release);
                while (holdWorkerActive.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                workerInWork.store(false, std::memory_order_release);
            }
        }
    });

    uint64_t signaled = 0ULL;
    uint64_t skipped = 0ULL;
    uint64_t burstSkipped = 0ULL;
    bool writeFailed = false;
    uint8_t report[4]{};

    // Wait for the worker to park (InputWaiters == 1) so frame 1 wakes it
    // through the event path and enters the active work window.
    auto waiters = std::atomic_ref<int32_t>(
        *reinterpret_cast<int32_t*>(signalSec.data() + SIGNAL_OFFSET_INPUT_WAITERS));
    const auto parkDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (waiters.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < parkDeadline) {
        std::this_thread::yield();
    }

    auto submitOne = [&](uint32_t frameNo, bool inDeterministicBurst) {
        storeU32(report, frameNo);
        uint32_t seq = 0U;
        if (!writeInputFrame(inputSec.data(), report, sizeof(report), nullptr, &seq)) {
            writeFailed = true;
            return;
        }
        const SignalDecision d = evaluateSignalGate(signalSec.data(), seq, true, false);
        if (d.ringInput) {
            setInputEvent();
            ++signaled;
        } else {
            ++skipped;
            if (inDeterministicBurst) ++burstSkipped;
        }
    };

    // Frame 1 wakes the parked worker into its active work window.
    submitOne(1U, false);
    const auto workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!workerInWork.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < workDeadline) {
        std::this_thread::yield();
    }
    EXPECT(workerInWork.load(std::memory_order_acquire));

    // Phase 1: deterministic burst while worker is active (InputWaiters == 0).
    // Every frame must hand off / coalesce in userspace with zero SetEvent calls.
    for (uint32_t i = 2U; i <= BURST_FRAMES + 1U && !writeFailed; ++i) { submitOne(i, true); }
    holdWorkerActive.store(false, std::memory_order_release);

    const uint32_t burstFinalSeq = (BURST_FRAMES + 1U) * 2U;
    const auto burstDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (workerObservedSeq.load(std::memory_order_acquire) < burstFinalSeq &&
           std::chrono::steady_clock::now() < burstDeadline) {
        std::this_thread::yield();
    }

    // Phase 2: free-running concurrent stress across the remaining frames with
    // periodic idle pauses so both handoff and event-wake races are hammered.
    for (uint32_t i = BURST_FRAMES + 2U; i <= TOTAL_FRAMES && !writeFailed; ++i) {
        submitOne(i, false);
        if ((i % 2000U) == 0U) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (workerObservedSeq.load(std::memory_order_acquire) < FINAL_SEQ &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const uint32_t finalObserved = workerObservedSeq.load(std::memory_order_acquire);

    {
        std::lock_guard<std::mutex> lk(evMtx);
        stopWorker = true;
    }
    evCv.notify_all();
    worker.join();

    EXPECT(!writeFailed);
    EXPECT_EQ(finalObserved, FINAL_SEQ);
    EXPECT(!workerBadSeq.load(std::memory_order_acquire));
    EXPECT_EQ(burstSkipped, static_cast<uint64_t>(BURST_FRAMES));
    EXPECT(skipped >= static_cast<uint64_t>(BURST_FRAMES));
    EXPECT(signaled > 0ULL);
    EXPECT(workerHandoffs.load(std::memory_order_relaxed) > 0ULL);
}

// ── output ring ────────────────────────────────────────────────────────────

// Publish one packet the way the driver does: reserve Head, fill the slot,
// publish the slot SeqNo last.
static void ringPublish(uint8_t* sec, uint8_t source, uint8_t reportId,
                        const std::vector<uint8_t>& data) {
    const uint32_t newSeq = u32at(sec, 0) + 1;
    storeU32(sec, newSeq);
    uint8_t* slot =
        sec + OUTPUT_HEADER_SIZE + ((newSeq - 1) % OUTPUT_RING_SLOTS) * OUTPUT_SLOT_SIZE;
    slot[OUTPUT_SLOT_SOURCE_OFFSET] = source;
    slot[OUTPUT_SLOT_REPORT_ID_OFFSET] = reportId;
    storeU16(slot + OUTPUT_SLOT_SIZE_OFFSET, static_cast<uint16_t>(data.size()));
    if (!data.empty()) std::memcpy(slot + OUTPUT_SLOT_DATA_OFFSET, data.data(), data.size());
    storeU32(slot + OUTPUT_SLOT_SEQNO_OFFSET, newSeq);
}

static void test_ring_reader_basics() {
    TEST("readNextOutputPacket — drains published packets in order");
    std::vector<uint8_t> sec(OUTPUT_SECTION_SIZE, 0);
    uint32_t cursor = 0;
    OutputPacket pkt;
    EXPECT(!readNextOutputPacket(sec.data(), cursor, pkt)); // empty ring

    ringPublish(sec.data(), OUTPUT_SOURCE_XINPUT, 0, {0x00, 0x08, 0x40, 0x80, 0x00});
    ringPublish(sec.data(), OUTPUT_SOURCE_HID_OUTPUT, 0x05, {0x01, 0, 0, 0x11, 0x22});

    EXPECT(readNextOutputPacket(sec.data(), cursor, pkt));
    EXPECT_EQ(pkt.source, OUTPUT_SOURCE_XINPUT);
    EXPECT_EQ(pkt.size, (uint16_t)5);
    EXPECT_EQ(pkt.data[2], (uint8_t)0x40);
    EXPECT_EQ(pkt.data[3], (uint8_t)0x80);

    EXPECT(readNextOutputPacket(sec.data(), cursor, pkt));
    EXPECT_EQ(pkt.source, OUTPUT_SOURCE_HID_OUTPUT);
    EXPECT_EQ(pkt.reportId, (uint8_t)0x05);
    EXPECT_EQ(pkt.data[3], (uint8_t)0x11);

    EXPECT(!readNextOutputPacket(sec.data(), cursor, pkt)); // drained
    EXPECT_EQ(cursor, (uint32_t)2);
}

static void test_ring_reader_lap_skip() {
    TEST("readNextOutputPacket — a lapped reader skips to the oldest readable");
    std::vector<uint8_t> sec(OUTPUT_SECTION_SIZE, 0);
    uint32_t cursor = 0;
    for (uint32_t i = 0; i < OUTPUT_RING_SLOTS + 10; i++) {
        ringPublish(sec.data(), OUTPUT_SOURCE_HID_OUTPUT, 0x05, {static_cast<uint8_t>(i & 0xFFU)});
    }
    OutputPacket pkt;
    EXPECT(readNextOutputPacket(sec.data(), cursor, pkt));
    // Head = 74; oldest readable = 74 - 64 + 1 = 11.
    EXPECT_EQ(cursor, (uint32_t)11);
    EXPECT_EQ(pkt.data[0], (uint8_t)10);
    int drained = 1;
    while (readNextOutputPacket(sec.data(), cursor, pkt)) drained++;
    EXPECT_EQ(drained, (int)OUTPUT_RING_SLOTS);
    EXPECT_EQ(cursor, (uint32_t)(OUTPUT_RING_SLOTS + 10));
}

static void test_ring_reader_reserved_but_unpublished() {
    TEST("readNextOutputPacket — a reserved-but-unwritten slot reads as no data");
    std::vector<uint8_t> sec(OUTPUT_SECTION_SIZE, 0);
    uint32_t cursor = 0;
    // Producer bumped Head but hasn't published the slot SeqNo yet.
    storeU32(sec.data(), 1);
    OutputPacket pkt;
    EXPECT(!readNextOutputPacket(sec.data(), cursor, pkt));
    EXPECT_EQ(cursor, (uint32_t)0); // cursor unchanged; retried on next wake
}

static void test_ring_reader_size_clamp() {
    TEST("readNextOutputPacket — corrupt DataSize clamped to slot capacity");
    std::vector<uint8_t> sec(OUTPUT_SECTION_SIZE, 0);
    uint32_t cursor = 0;
    ringPublish(sec.data(), OUTPUT_SOURCE_HID_OUTPUT, 0x02, {});
    uint8_t* slot = sec.data() + OUTPUT_HEADER_SIZE;
    storeU16(slot + OUTPUT_SLOT_SIZE_OFFSET, 0xFFFF);
    OutputPacket pkt;
    EXPECT(readNextOutputPacket(sec.data(), cursor, pkt));
    EXPECT_EQ(pkt.size, (uint16_t)OUTPUT_SLOT_DATA_CAPACITY);
}

int main() {
    return satellite::test::runMain("hidmaestro_wire", [] {
        test_layout_offsets();
        test_legacy_frame_seqlock_and_payload();
        test_gip_slice();
        test_seqlock_advances_each_write();
        test_legacy_capacity_guard();
        test_extended_frame();
        test_extended_capacity_guard();
        test_mode_switch_clears_extended();
        test_zero_length_frame();
        test_seqno_wrap_and_out_param();
        test_signal_section_validation();
        test_signal_gate_branches();
        test_signal_gate_multithreaded_stress();
        test_ring_reader_basics();
        test_ring_reader_lap_skip();
        test_ring_reader_reserved_but_unpublished();
        test_ring_reader_size_clamp();
    });
}
