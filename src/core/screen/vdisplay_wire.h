// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure C++20 lock-free shared-memory IPC wire protocol shared verbatim between
// Satellite's host adapter and the Windows SatelliteVDisplay UMDF2 driver &
// broker. Zero OS headers: compiled and tested on macOS, Linux, and Windows.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

namespace satellite::screen {

inline constexpr uint32_t VDISPLAY_CONTROL_MAGIC = 0x53564431U; // "SVD1"
inline constexpr uint32_t VDISPLAY_PROTOCOL_VERSION = 1U;
inline constexpr size_t VDISPLAY_CONTROL_SECTION_BYTES = 4096U;

inline constexpr uint32_t VDISPLAY_AU_RING_MAGIC = 0x53564155U; // "SVAU"
inline constexpr uint32_t VDISPLAY_AU_RING_SLOTS = 8U;
inline constexpr uint32_t VDISPLAY_AU_SLOT_PAYLOAD_BYTES = 4U * 1024U * 1024U;

inline constexpr uint32_t VDISPLAY_CURSOR_MAX_DIM = 256U;
inline constexpr uint32_t VDISPLAY_CURSOR_MAX_SHAPE_BYTES =
    VDISPLAY_CURSOR_MAX_DIM * VDISPLAY_CURSOR_MAX_DIM * 4U;
inline constexpr size_t VDISPLAY_CURSOR_SECTION_BYTES = size_t{288} * 1024U;

// Capabilities mask bits in VDisplayVersionHeader::capabilitiesMask.
inline constexpr uint32_t VDISPLAY_CAP_IN_DRIVER_ENCODE = 1U << 0U;
inline constexpr uint32_t VDISPLAY_CAP_HDR10 = 1U << 1U;
inline constexpr uint32_t VDISPLAY_CAP_REALTIME_GPU_PRIO = 1U << 2U;
inline constexpr uint32_t VDISPLAY_CAP_HW_CURSOR = 1U << 3U;
inline constexpr uint32_t VDISPLAY_CAP_REFRESH_1000HZ = 1U << 4U;

// Driver state values in VDisplayDriverStatus::state.
inline constexpr uint32_t VDISPLAY_STATE_IDLE = 0U;
inline constexpr uint32_t VDISPLAY_STATE_STREAMING = 1U;
inline constexpr uint32_t VDISPLAY_STATE_BLOCKED = 2U;
inline constexpr uint32_t VDISPLAY_STATE_STALLED = 3U;
inline constexpr uint32_t VDISPLAY_STATE_FAILED = 4U;

// Access-unit slot flags in VDisplayAuSlotHeader::flags.
inline constexpr uint32_t VDISPLAY_AU_FLAG_KEYFRAME = 1U << 0U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_HDR10 = 1U << 1U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_CHANGED = 1U << 2U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_LEFT_OUT = 1U << 3U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_CANNOT_PREDICT = 1U << 4U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_BLOCKED = 1U << 5U;
inline constexpr uint32_t VDISPLAY_AU_FLAG_FAILED = 1U << 6U;

struct alignas(64) VDisplayVersionHeader {
    uint32_t magic = VDISPLAY_CONTROL_MAGIC;
    uint32_t protocolVersion = VDISPLAY_PROTOCOL_VERSION;
    uint32_t driverVersion[4] = {};
    uint32_t capabilitiesMask = 0U;
    uint32_t reserved[9] = {};
};
static_assert(sizeof(VDisplayVersionHeader) == 64U);

struct VDisplayOrderSnapshot {
    uint32_t orderId = 0U;
    uint8_t kind = 0U;
    uint8_t codec = 0U;
    uint8_t hdr10 = 0U;
    uint8_t cursorSeparate = 0U;
    uint32_t frame = 0U;
    uint32_t refFrame = 0U;
    uint32_t targetBytes = 0U;
    uint32_t maxBytes = 0U;
    uint64_t bitsPerSecond = 0ULL;
    uint32_t encodeWidth = 0U;
    uint32_t encodeHeight = 0U;
    uint32_t encodeFps = 0U;
    uint64_t hostHeartbeatUs = 0ULL;
    bool operator==(const VDisplayOrderSnapshot&) const = default;
};

struct alignas(64) VDisplayOrderMailbox {
    std::atomic<uint32_t> seqNo{0U};
    uint32_t orderId = 0U;
    uint8_t kind = 0U;
    uint8_t codec = 0U;
    uint8_t hdr10 = 0U;
    uint8_t cursorSeparate = 0U;
    uint32_t frame = 0U;
    uint32_t refFrame = 0U;
    uint32_t targetBytes = 0U;
    uint32_t maxBytes = 0U;
    uint64_t bitsPerSecond = 0ULL;
    uint32_t encodeWidth = 0U;
    uint32_t encodeHeight = 0U;
    uint32_t encodeFps = 0U;
    uint32_t pad0 = 0U;
    uint64_t hostHeartbeatUs = 0ULL;
};
static_assert(sizeof(VDisplayOrderMailbox) == 64U);

struct VDisplayStatusSnapshot {
    uint32_t state = VDISPLAY_STATE_IDLE;
    uint32_t activeWidth = 0U;
    uint32_t activeHeight = 0U;
    uint32_t activeRefreshHz = 0U;
    uint8_t activeColorSpace = 0U;
    uint8_t activeEncoder = 0U;
    uint8_t bypassActive = 0U;
    uint8_t realtimeGpuPrio = 0U;
    uint32_t lastCaptureWaitUs = 0U;
    uint32_t lastEncodeUs = 0U;
    int64_t lastErrorCode = 0;
    uint8_t lastErrorStage = 0U;
    uint64_t driverHeartbeatUs = 0ULL;
    uint64_t qpcFrequency = 0ULL;
    bool operator==(const VDisplayStatusSnapshot&) const = default;
};

struct alignas(64) VDisplayDriverStatus {
    std::atomic<uint32_t> seqNo{0U};
    uint32_t state = VDISPLAY_STATE_IDLE;
    uint32_t activeWidth = 0U;
    uint32_t activeHeight = 0U;
    uint32_t activeRefreshHz = 0U;
    uint8_t activeColorSpace = 0U;
    uint8_t activeEncoder = 0U;
    uint8_t bypassActive = 0U;
    uint8_t realtimeGpuPrio = 0U;
    uint32_t lastCaptureWaitUs = 0U;
    uint32_t lastEncodeUs = 0U;
    int64_t lastErrorCode = 0;
    uint8_t lastErrorStage = 0U;
    uint8_t pad0[7] = {};
    uint64_t driverHeartbeatUs = 0ULL;
    uint64_t qpcFrequency = 0ULL;
};
static_assert(sizeof(VDisplayDriverStatus) == 64U);

struct alignas(64) VDisplayControlBlock {
    VDisplayVersionHeader version;
    VDisplayOrderMailbox order;
    VDisplayDriverStatus status;
    alignas(64) std::atomic<uint64_t> surfaceSeq{0ULL};
    uint8_t surfaceSeqPad[56] = {};
    uint8_t reserved[VDISPLAY_CONTROL_SECTION_BYTES - sizeof(VDisplayVersionHeader) -
                     sizeof(VDisplayOrderMailbox) - sizeof(VDisplayDriverStatus) - 64U] = {};
};

static_assert(sizeof(VDisplayControlBlock) == VDISPLAY_CONTROL_SECTION_BYTES);

struct alignas(64) VDisplayAuRingHeader {
    uint32_t magic = VDISPLAY_AU_RING_MAGIC;
    uint32_t slotCount = VDISPLAY_AU_RING_SLOTS;
    uint32_t slotPayloadBytes = VDISPLAY_AU_SLOT_PAYLOAD_BYTES;
    uint32_t slotStrideBytes = 0U;
    uint8_t headerPad[48] = {};
    std::atomic<uint64_t> writePos{0ULL};
    uint8_t writePad[56] = {};
    std::atomic<uint64_t> readPos{0ULL};
    uint8_t readPad[56] = {};
    std::atomic<uint64_t> overflowDrops{0ULL};
    uint8_t dropPad[56] = {};
};
static_assert(sizeof(VDisplayAuRingHeader) == 256U);
static_assert(offsetof(VDisplayAuRingHeader, writePos) == 64U);
static_assert(offsetof(VDisplayAuRingHeader, readPos) == 128U);
static_assert(offsetof(VDisplayAuRingHeader, overflowDrops) == 192U);

struct alignas(64) VDisplayAuSlotHeader {
    uint32_t orderId = 0U;
    uint32_t frame = 0U;
    uint32_t refFrame = 0U;
    uint32_t payloadBytes = 0U;
    uint32_t flags = 0U;
    uint32_t captureWaitUs = 0U;
    uint32_t encodeUs = 0U;
    uint32_t pad0 = 0U;
    uint64_t captureQpc = 0ULL;
    int64_t errorCode = 0;
    uint8_t errorStage = 0U;
    uint8_t pad1[15] = {};
};

static_assert(sizeof(VDisplayAuSlotHeader) == 64U);

struct alignas(64) VDisplayCursorHeader {
    std::atomic<uint32_t> seqNo{0U};
    uint32_t shapeGen = 0U;
    uint8_t visible = 0U;
    uint8_t kind = 0U;
    uint16_t hotspotX = 0U;
    uint16_t hotspotY = 0U;
    uint16_t pad0 = 0U;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t pitch = 0U;
    uint32_t shapeBytes = 0U;
    uint8_t pad1[24] = {};
};

static_assert(sizeof(VDisplayCursorHeader) == 64U);
static_assert(sizeof(VDisplayCursorHeader) + VDISPLAY_CURSOR_MAX_SHAPE_BYTES <=
              VDISPLAY_CURSOR_SECTION_BYTES);

struct VDisplayCursorSnapshot {
    uint32_t shapeGen = 0U;
    bool visible = false;
    uint8_t kind = 0U;
    uint16_t hotspotX = 0U;
    uint16_t hotspotY = 0U;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t pitch = 0U;
    uint32_t shapeBytes = 0U;
};

void initControlBlock(VDisplayControlBlock& block, const uint32_t driverVersion[4],
                      uint32_t capabilitiesMask) noexcept;
bool validateControlBlock(const VDisplayControlBlock& block) noexcept;

void writeOrderMailbox(VDisplayOrderMailbox& mailbox, const VDisplayOrderSnapshot& order) noexcept;
bool readOrderMailbox(const VDisplayOrderMailbox& mailbox, VDisplayOrderSnapshot& out,
                      uint32_t maxAttempts = 8U) noexcept;

void writeDriverStatus(VDisplayDriverStatus& status, const VDisplayStatusSnapshot& snap) noexcept;
bool readDriverStatus(const VDisplayDriverStatus& status, VDisplayStatusSnapshot& out,
                      uint32_t maxAttempts = 8U) noexcept;

// Computes total byte size of an AU ring with `slotCount` slots and `slotPayloadBytes` each.
size_t vdisplayAuRingBytes(uint32_t slotCount = VDISPLAY_AU_RING_SLOTS,
                           uint32_t slotPayloadBytes = VDISPLAY_AU_SLOT_PAYLOAD_BYTES) noexcept;

bool initAuRing(std::span<uint8_t> memory, uint32_t slotCount = VDISPLAY_AU_RING_SLOTS,
                uint32_t slotPayloadBytes = VDISPLAY_AU_SLOT_PAYLOAD_BYTES) noexcept;
bool validateAuRing(std::span<const uint8_t> memory) noexcept;

// Lock-free SPSC push/pop on a mapped AU ring section.
bool pushAuRing(std::span<uint8_t> ringMemory, const VDisplayAuSlotHeader& header,
                std::span<const uint8_t> payload) noexcept;
bool popAuRing(std::span<uint8_t> ringMemory, VDisplayAuSlotHeader& outHeader,
               std::span<uint8_t> outPayload, size_t& outBytes) noexcept;

// Lock-free seqlock cursor section producer/consumer.
bool writeCursorSection(std::span<uint8_t> section, const VDisplayCursorSnapshot& meta,
                        std::span<const uint8_t> shapeBytes) noexcept;
bool readCursorSection(std::span<const uint8_t> section, VDisplayCursorSnapshot& outMeta,
                       std::span<uint8_t> outShapeBuffer, uint32_t maxAttempts = 8U) noexcept;

// Overflow-safe QPC delta conversion to microseconds.
uint64_t qpcDeltaToUs(uint64_t qpcNow, uint64_t qpcThen, uint64_t qpcFrequency) noexcept;

} // namespace satellite::screen
