// SPDX-License-Identifier: MIT
#include "core/screen/satdisplay_protocol.h"

#include <algorithm>

namespace satdisplay {

namespace {

constexpr char FIRST_PRINTABLE = 0x20;
constexpr char LAST_PRINTABLE = 0x7e;
constexpr std::uint64_t LATEST_SLOT_MASK = (1ULL << LATEST_SLOT_BITS) - 1;

bool hasSecret(const Capability& capability) {
    return std::any_of(capability.begin(), capability.end(),
                       [](const std::uint8_t byte) { return byte != 0; });
}

bool timeoutFits(const std::uint32_t milliseconds) {
    return milliseconds >= MIN_LEASE_TIMEOUT_MS && milliseconds <= MAX_LEASE_TIMEOUT_MS;
}

bool sideFits(const std::uint32_t millimetres) {
    return millimetres >= MIN_PHYSICAL_MILLIMETRES && millimetres <= MAX_PHYSICAL_MILLIMETRES;
}

bool physicalFits(const std::uint32_t width, const std::uint32_t height) {
    return (width == 0 && height == 0) || (sideFits(width) && sideFits(height));
}

std::size_t nameLength(const std::array<char, NAME_BYTES>& name) {
    return static_cast<std::size_t>(std::find(name.begin(), name.end(), '\0') - name.begin());
}

bool nameFits(const std::array<char, NAME_BYTES>& name) {
    const std::size_t length = nameLength(name);
    if (length == 0 || length > NAME_CHARS) { return false; }
    const auto text = name.begin() + static_cast<std::ptrdiff_t>(length);
    const bool printable = std::all_of(name.begin(), text, [](const char character) {
        return character >= FIRST_PRINTABLE && character <= LAST_PRINTABLE;
    });
    const bool padded = std::all_of(text, name.end(), [](const char byte) { return byte == '\0'; });
    return printable && padded && name.front() != ' ' && name[length - 1] != ' ';
}

Invalid modeProblem(const WireMode& mode) {
    if (mode.width < MIN_WIDTH || mode.width > MAX_WIDTH || mode.height < MIN_HEIGHT ||
        mode.height > MAX_HEIGHT) {
        return Invalid::ModeSize;
    }
    if (mode.refreshMillihertz < MIN_REFRESH_MILLIHERTZ ||
        mode.refreshMillihertz > MAX_REFRESH_MILLIHERTZ) {
        return Invalid::ModeRefresh;
    }
    return Invalid::None;
}

Invalid modesProblem(const CreateRequest& request) {
    if (request.modeCount == 0 || request.modeCount > MAX_MODES) { return Invalid::ModeCount; }
    const auto used = request.modes.begin() + request.modeCount;
    for (auto mode = request.modes.begin(); mode != used; ++mode) {
        if (const Invalid problem = modeProblem(*mode); problem != Invalid::None) {
            return problem;
        }
        if (std::find(request.modes.begin(), mode, *mode) != mode) {
            return Invalid::DuplicateMode;
        }
    }
    const bool unusedEmpty = std::all_of(used, request.modes.end(),
                                         [](const WireMode& mode) { return mode == WireMode{}; });
    return unusedEmpty ? Invalid::None : Invalid::Reserved;
}

template <typename Request> Invalid frameRequestProblem(const Request& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    if (request.leaseId == 0) { return Invalid::LeaseId; }
    if (request.displayId == 0) { return Invalid::DisplayId; }
    return hasSecret(request.capability) ? Invalid::None : Invalid::Capability;
}

} // namespace

Invalid validate(const CreateRequest& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    if (request.leaseId == 0) { return Invalid::LeaseId; }
    if (request.displayId == 0) { return Invalid::DisplayId; }
    if (!hasSecret(request.capability)) { return Invalid::Capability; }
    if (!timeoutFits(request.leaseTimeoutMs)) { return Invalid::LeaseTimeout; }
    if ((request.flags & ~CREATE_FLAGS_KNOWN) != 0U) { return Invalid::Flags; }
    if (request.reserved != 0) { return Invalid::Reserved; }
    if (!physicalFits(request.widthMillimetres, request.heightMillimetres)) {
        return Invalid::PhysicalSize;
    }
    if (!nameFits(request.name)) { return Invalid::Name; }
    return modesProblem(request);
}

Invalid validate(const RemoveRequest& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    if (request.leaseId == 0) { return Invalid::LeaseId; }
    return request.displayId == 0 ? Invalid::DisplayId : Invalid::None;
}

Invalid validate(const FeedRequest& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    if (request.leaseId == 0) { return Invalid::LeaseId; }
    if (!timeoutFits(request.leaseTimeoutMs)) { return Invalid::LeaseTimeout; }
    return request.reserved != 0 ? Invalid::Reserved : Invalid::None;
}

Invalid validate(const ReleaseRequest& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    return request.leaseId == 0 ? Invalid::LeaseId : Invalid::None;
}

Invalid validate(const ReclaimRequest& request) {
    if (request.api != API_NAMESPACE) { return Invalid::Namespace; }
    if (request.displayId == 0) { return Invalid::DisplayId; }
    if (request.newLeaseId == 0) { return Invalid::LeaseId; }
    if (!hasSecret(request.capability)) { return Invalid::Capability; }
    if (!timeoutFits(request.leaseTimeoutMs)) { return Invalid::LeaseTimeout; }
    return request.reserved != 0 ? Invalid::Reserved : Invalid::None;
}

Invalid validate(const VersionRequest& request) {
    return request.api == API_NAMESPACE ? Invalid::None : Invalid::Namespace;
}

Invalid validate(const QueryRequest& request) {
    return request.api == API_NAMESPACE ? Invalid::None : Invalid::Namespace;
}

Invalid validate(const FramesOpenRequest& request) {
    if (const Invalid frame = frameRequestProblem(request); frame != Invalid::None) {
        return frame;
    }
    if (request.flags != 0) { return Invalid::Flags; }
    return request.reserved != 0 ? Invalid::Reserved : Invalid::None;
}

Invalid validate(const FramesCloseRequest& request) {
    if (const Invalid frame = frameRequestProblem(request); frame != Invalid::None) {
        return frame;
    }
    return request.ringGeneration == 0 ? Invalid::RingGeneration : Invalid::None;
}

std::optional<LatestFrame> unpackLatest(const std::uint64_t word) {
    const LatestFrame frame{word >> LATEST_SLOT_BITS,
                            static_cast<std::uint32_t>(word & LATEST_SLOT_MASK)};
    if (frame.sequence == 0 || frame.slot >= FRAME_SLOTS) { return std::nullopt; }
    return frame;
}

std::optional<RingEnd> ringEndOf(const std::uint32_t value) {
    if (value > wire(RingEnd::Changed)) { return std::nullopt; }
    return static_cast<RingEnd>(value);
}

std::string_view nameOf(const CreateRequest& request) {
    return {request.name.data(), nameLength(request.name)};
}

std::optional<ReplyStatus> replyStatusOf(const std::uint32_t value) {
    if (value > wire(ReplyStatus::FramesUnavailable)) { return std::nullopt; }
    return static_cast<ReplyStatus>(value);
}

std::optional<Invalid> invalidOf(const std::uint32_t value) {
    if (value > wire(Invalid::RingGeneration)) { return std::nullopt; }
    return static_cast<Invalid>(value);
}

std::optional<DisplayPhase> displayPhaseOf(const std::uint32_t value) {
    if (value < wire(DisplayPhase::Arriving) || value > wire(DisplayPhase::Departing)) {
        return std::nullopt;
    }
    return static_cast<DisplayPhase>(value);
}

} // namespace satdisplay
