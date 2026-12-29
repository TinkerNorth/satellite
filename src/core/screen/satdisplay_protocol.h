// SPDX-License-Identifier: MIT
// The control protocol between the Satellite host and SatelliteDisplay.dll (Protocol 1.2):
// IOCTLs on the device interface below, METHOD_BUFFERED, one fixed-size request and one
// fixed-size reply each. Every request starts with API_NAMESPACE and every reply with
// ReplyHeader. Layouts are fixed so MSVC (the driver) and MinGW (the host) agree.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace satdisplay {

// The Windows GUID layout.
struct Guid {
    std::uint32_t data1{};
    std::uint16_t data2{};
    std::uint16_t data3{};
    std::array<std::uint8_t, 8> data4{};

    friend bool operator==(const Guid&, const Guid&) = default;
};
static_assert(sizeof(Guid) == 16);

inline constexpr Guid DEVICE_INTERFACE{
    0x27676b45U, 0xe314, 0x4f36, {0xaf, 0xc5, 0x2a, 0xd7, 0xcf, 0x50, 0x8a, 0xfc}};
inline constexpr Guid API_NAMESPACE{
    0x0e1eadb6U, 0x8cf3, 0x4c90, {0xb8, 0xab, 0x27, 0x5c, 0xc5, 0xd7, 0x24, 0x88}};

inline constexpr std::uint16_t PROTOCOL_MAJOR = 1;
inline constexpr std::uint16_t PROTOCOL_MINOR = 2;

inline constexpr std::uint32_t MAX_DISPLAYS = 8;
inline constexpr std::uint32_t LEGACY_V11_MAX_DISPLAYS = 4;
inline constexpr std::uint32_t MAX_MODES = 8;
inline constexpr std::size_t NAME_BYTES = 16;
// A name is what an EDID's monitor name descriptor holds: up to twelve characters.
inline constexpr std::size_t NAME_CHARS = 12;
inline constexpr std::size_t CAPABILITY_BYTES = 32;
inline constexpr std::uint32_t FRAME_SLOTS = 4;
inline constexpr std::size_t FRAME_PAGE_BYTES = 4096;

// Protocol 1.2 CreateRequest::flags bits.
inline constexpr std::uint32_t CREATE_FLAG_HDR10 = 1U << 0U;
inline constexpr std::uint32_t CREATE_FLAG_WIDE_COLOR = 1U << 1U;
inline constexpr std::uint32_t CREATE_FLAGS_KNOWN = CREATE_FLAG_HDR10 | CREATE_FLAG_WIDE_COLOR;

inline constexpr std::uint32_t MIN_WIDTH = 320;
inline constexpr std::uint32_t MAX_WIDTH = 7680;
inline constexpr std::uint32_t MIN_HEIGHT = 200;
inline constexpr std::uint32_t MAX_HEIGHT = 4320;
inline constexpr std::uint32_t MIN_REFRESH_MILLIHERTZ = 1'000;
// 500 Hz keeps a mode's line rate (refresh times height) within 32 bits.
inline constexpr std::uint32_t MAX_REFRESH_MILLIHERTZ = 500'000;
inline constexpr std::uint32_t MIN_LEASE_TIMEOUT_MS = 3'000;
inline constexpr std::uint32_t MAX_LEASE_TIMEOUT_MS = 300'000;
inline constexpr std::uint32_t MIN_PHYSICAL_MILLIMETRES = 10;
inline constexpr std::uint32_t MAX_PHYSICAL_MILLIMETRES = 2'550;
inline constexpr std::uint32_t DEFAULT_WIDTH_MILLIMETRES = 600;
inline constexpr std::uint32_t DEFAULT_HEIGHT_MILLIMETRES = 340;

// CTL_CODE(FILE_DEVICE_UNKNOWN, function, METHOD_BUFFERED, access).
inline constexpr std::uint32_t FILE_DEVICE_UNKNOWN_TYPE = 0x22;
inline constexpr std::uint32_t ACCESS_ANY = 0;
inline constexpr std::uint32_t ACCESS_READ = 1;
inline constexpr std::uint32_t ACCESS_READ_WRITE = 3;

constexpr std::uint32_t controlCode(const std::uint32_t function, const std::uint32_t access) {
    return (FILE_DEVICE_UNKNOWN_TYPE << 16U) | (access << 14U) | (function << 2U);
}

inline constexpr std::uint32_t IOCTL_VERSION = controlCode(0x800, ACCESS_ANY);
inline constexpr std::uint32_t IOCTL_CREATE = controlCode(0x801, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_REMOVE = controlCode(0x802, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_FEED = controlCode(0x803, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_RELEASE = controlCode(0x804, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_RECLAIM = controlCode(0x805, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_QUERY = controlCode(0x806, ACCESS_READ);
inline constexpr std::uint32_t IOCTL_FRAMES_OPEN = controlCode(0x807, ACCESS_READ_WRITE);
inline constexpr std::uint32_t IOCTL_FRAMES_CLOSE = controlCode(0x808, ACCESS_READ_WRITE);

enum class ReplyStatus : std::uint8_t {
    Ok = 0,
    InvalidRequest = 1,
    DriverUnhealthy = 2,
    AdapterNotReady = 3,
    TooManyDisplays = 4,
    DisplayExists = 5,
    IdentityInUse = 6,
    LeaseNotFound = 7,
    DisplayNotFound = 8,
    NotOwner = 9,
    DisplayStackFailed = 10,
    DisplayStackTimedOut = 11,
    DisplayNotShown = 12,
    FramesUnavailable = 13,
};

enum class Invalid : std::uint8_t {
    None = 0,
    Namespace = 1,
    LeaseId = 2,
    DisplayId = 3,
    Capability = 4,
    LeaseTimeout = 5,
    Flags = 6,
    Reserved = 7,
    PhysicalSize = 8,
    Name = 9,
    ModeCount = 10,
    ModeSize = 11,
    ModeRefresh = 12,
    DuplicateMode = 13,
    RingGeneration = 14,
};

struct WireMode {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t refreshMillihertz{};

    friend bool operator==(const WireMode&, const WireMode&) = default;
};

struct AdapterLuid {
    std::uint32_t low{};
    std::int32_t high{};

    friend bool operator==(const AdapterLuid&, const AdapterLuid&) = default;
};

using Capability = std::array<std::uint8_t, CAPABILITY_BYTES>;

struct ReplyHeader {
    Guid api{API_NAMESPACE};
    std::uint32_t status{};
    std::uint32_t detail{};
};

struct VersionRequest {
    Guid api{API_NAMESPACE};
};

struct VersionReply {
    ReplyHeader header;
    std::uint16_t major{PROTOCOL_MAJOR};
    std::uint16_t minor{PROTOCOL_MINOR};
    std::uint32_t maxDisplays{MAX_DISPLAYS};
    std::uint32_t maxModes{MAX_MODES};
    std::uint32_t healthy{};
};

struct CreateRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
    std::uint64_t displayId{};
    Capability capability{};
    std::uint32_t leaseTimeoutMs{};
    std::uint32_t flags{};
    AdapterLuid renderAdapter{};
    std::uint32_t widthMillimetres{};
    std::uint32_t heightMillimetres{};
    std::array<char, NAME_BYTES> name{};
    std::uint32_t modeCount{};
    std::array<WireMode, MAX_MODES> modes{};
    std::uint32_t reserved{};
};

struct DisplayReply {
    ReplyHeader header;
    std::uint64_t leaseId{};
    std::uint64_t displayId{};
    AdapterLuid adapter{};
    std::uint32_t targetId{};
    std::uint32_t connectorIndex{};
    std::uint32_t leaseTimeoutMs{};
    std::uint32_t reserved{};
};

struct RemoveRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
    std::uint64_t displayId{};
};

struct FeedRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
    std::uint32_t leaseTimeoutMs{};
    std::uint32_t reserved{};
};

struct ReleaseRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
};

struct ReclaimRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t displayId{};
    std::uint64_t newLeaseId{};
    Capability capability{};
    std::uint32_t leaseTimeoutMs{};
    std::uint32_t reserved{};
};

struct StatusReply {
    ReplyHeader header;
};

struct QueryRequest {
    Guid api{API_NAMESPACE};
};

enum class DisplayPhase : std::uint8_t {
    Arriving = 1,
    Live = 2,
    Departing = 3,
};

struct DisplayState {
    std::uint64_t displayId{};
    AdapterLuid adapter{};
    std::uint32_t targetId{};
    std::uint32_t connectorIndex{};
    std::uint32_t phase{};
    WireMode preferred{};
};

struct QueryReply {
    ReplyHeader header;
    std::uint32_t count{};
    std::uint32_t reserved{};
    std::array<DisplayState, MAX_DISPLAYS> displays{};
};

inline constexpr std::uint64_t SLOT_FREE_KEY = 0;
inline constexpr std::uint64_t SLOT_WRITTEN_KEY = 1;

struct FramesOpenRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
    std::uint64_t displayId{};
    Capability capability{};
    std::uint32_t flags{};
    std::uint32_t reserved{};
};

struct FramesReply {
    ReplyHeader header;
    std::uint64_t ringGeneration{};
    AdapterLuid adapter{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    std::uint32_t slotCount{};
    std::array<std::uint64_t, FRAME_SLOTS> textures{};
    std::uint64_t page{};
    std::uint64_t frameEvent{};
};

struct FramesCloseRequest {
    Guid api{API_NAMESPACE};
    std::uint64_t leaseId{};
    std::uint64_t displayId{};
    Capability capability{};
    std::uint64_t ringGeneration{};
};

// Protocol 1.2 frame slot metadata written under the slot's keyed mutex, carrying
// live HDR10/WCG color space and mastering luminance alongside QPC timestamps.
struct FrameSlot {
    std::uint64_t sequence{};
    std::uint64_t acquiredQpc{};
    std::uint64_t presentQpc{};
    std::uint64_t frameNumber{};
    std::uint32_t colorSpace{};   // DXGI_COLOR_SPACE_TYPE
    std::uint16_t sdrWhiteNits{}; // IDDCX_METADATA2::SdrWhiteLevel (80 for SDR)
    std::uint16_t peakNits{};     // MaxMasteringLuminance (whole nits, 0 when SDR)
};

enum class RingEnd : std::uint8_t {
    Live = 0,
    Closed = 1,
    DisplayGone = 2,
    Changed = 3,
};

struct FramePage {
    Guid api{API_NAMESPACE};
    std::uint64_t ringGeneration{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    std::uint32_t slotCount{};
    std::uint64_t latest{};
    std::uint32_t ended{};
    std::uint32_t reserved{};
    std::array<FrameSlot, FRAME_SLOTS> slots{};
};

static_assert(sizeof(WireMode) == 12 && sizeof(AdapterLuid) == 8 && sizeof(ReplyHeader) == 24);
static_assert(sizeof(VersionRequest) == 16 && sizeof(VersionReply) == 40);
static_assert(sizeof(CreateRequest) == 208 && offsetof(CreateRequest, modes) == 108);
static_assert(sizeof(DisplayReply) == 64 && offsetof(DisplayReply, leaseId) == 24);
static_assert(sizeof(RemoveRequest) == 32 && sizeof(FeedRequest) == 32);
static_assert(sizeof(ReleaseRequest) == 24 && sizeof(ReclaimRequest) == 72);
static_assert(sizeof(StatusReply) == 24 && sizeof(QueryRequest) == 16);
static_assert(sizeof(DisplayState) == 40 && sizeof(QueryReply) == 352);
static_assert(sizeof(FramesOpenRequest) == 72 && sizeof(FramesCloseRequest) == 72);
static_assert(sizeof(FramesReply) == 104 && offsetof(FramesReply, textures) == 56);
static_assert(sizeof(FrameSlot) == 40 && sizeof(FramePage) == 216);
static_assert(offsetof(FramePage, latest) == 40 && offsetof(FramePage, slots) == 56);
static_assert(sizeof(FramePage) <= FRAME_PAGE_BYTES);

inline constexpr unsigned LATEST_SLOT_BITS = 8;

struct LatestFrame {
    std::uint64_t sequence{};
    std::uint32_t slot{};

    friend bool operator==(const LatestFrame&, const LatestFrame&) = default;
};

constexpr std::uint64_t packLatest(const LatestFrame frame) {
    return (frame.sequence << LATEST_SLOT_BITS) | frame.slot;
}

std::optional<LatestFrame> unpackLatest(std::uint64_t word);

Invalid validate(const CreateRequest& request);
Invalid validate(const RemoveRequest& request);
Invalid validate(const FeedRequest& request);
Invalid validate(const ReleaseRequest& request);
Invalid validate(const ReclaimRequest& request);
Invalid validate(const VersionRequest& request);
Invalid validate(const QueryRequest& request);
Invalid validate(const FramesOpenRequest& request);
Invalid validate(const FramesCloseRequest& request);

std::string_view nameOf(const CreateRequest& request);

constexpr std::uint32_t wire(const ReplyStatus status) {
    return static_cast<std::uint32_t>(status);
}
constexpr std::uint32_t wire(const Invalid invalid) { return static_cast<std::uint32_t>(invalid); }
constexpr std::uint32_t wire(const DisplayPhase phase) { return static_cast<std::uint32_t>(phase); }
constexpr std::uint32_t wire(const RingEnd end) { return static_cast<std::uint32_t>(end); }

std::optional<ReplyStatus> replyStatusOf(std::uint32_t value);
std::optional<Invalid> invalidOf(std::uint32_t value);
std::optional<DisplayPhase> displayPhaseOf(std::uint32_t value);
std::optional<RingEnd> ringEndOf(std::uint32_t value);

} // namespace satdisplay
