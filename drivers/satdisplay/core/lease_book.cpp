// SPDX-License-Identifier: MIT
#include "core/lease_book.h"

#include <algorithm>

namespace satdisplay {

static_assert(NAME_CHARS == EDID_NAME_CHARS);

namespace {

bool sameIdentity(const DisplaySpec& spec, const std::uint64_t displayId) {
    return readIdentity(spec.edid) == std::optional<EdidIdentity>(edidIdentityOf(displayId));
}

EdidOptions edidOptionsFor(const CreateRequest& request) {
    const bool sized = request.widthMillimetres != 0;
    EdidOptions options;
    options.identity = edidIdentityOf(request.displayId);
    options.width = request.modes[0].width;
    options.height = request.modes[0].height;
    options.refreshMillihertz = request.modes[0].refreshMillihertz;
    options.widthMillimetres = sized ? request.widthMillimetres : DEFAULT_WIDTH_MILLIMETRES;
    options.heightMillimetres = sized ? request.heightMillimetres : DEFAULT_HEIGHT_MILLIMETRES;
    options.name = nameOf(request);
    options.hdr10 = (request.flags & CREATE_FLAG_HDR10) != 0U;
    return options;
}

bool sameSecret(const Capability& held, const Capability& offered) {
    unsigned difference = 0U;
    for (std::size_t at = 0; at < held.size(); ++at) {
        difference |= static_cast<unsigned>(held[at]) ^ static_cast<unsigned>(offered[at]);
    }
    return difference == 0U;
}

template <typename Slots, typename Match> auto* firstIn(Slots& slots, const Match& match) {
    for (auto& slot : slots) {
        if (slot && match(*slot)) { return &*slot; }
    }
    return static_cast<decltype(&*slots[0])>(nullptr);
}

} // namespace

std::array<std::uint8_t, RESERVATION_BYTES> reservationBytes(const Reservations& reservations) {
    std::array<std::uint8_t, RESERVATION_BYTES> bytes{};
    for (std::size_t at = 0; at < bytes.size(); ++at) {
        bytes[at] = static_cast<std::uint8_t>(reservations[at / 8] >> (8 * (at % 8)));
    }
    return bytes;
}

std::optional<Reservations> reservationsFrom(const std::span<const std::uint8_t> bytes) {
    if (bytes.size() != RESERVATION_BYTES && bytes.size() != LEGACY_V11_RESERVATION_BYTES) {
        return std::nullopt;
    }
    Reservations reservations{};
    for (std::size_t at = 0; at < bytes.size(); ++at) {
        reservations[at / 8] |= std::uint64_t{bytes[at]} << (8 * (at % 8));
    }
    return reservations;
}

LeaseBook::LeaseBook(const Reservations& reservations) : reservations_(reservations) {}

LeaseBook::Record* LeaseBook::recordOf(const std::uint64_t displayId) {
    return firstIn(
        records_, [displayId](const Record& record) { return record.spec.displayId == displayId; });
}

const LeaseBook::Record* LeaseBook::recordOf(const std::uint64_t displayId) const {
    return firstIn(
        records_, [displayId](const Record& record) { return record.spec.displayId == displayId; });
}

LeaseBook::Lease* LeaseBook::leaseOf(const std::uint64_t leaseId) {
    return firstIn(leases_, [leaseId](const Lease& lease) { return lease.id == leaseId; });
}

const LeaseBook::Lease* LeaseBook::leaseOf(const std::uint64_t leaseId) const {
    return firstIn(leases_, [leaseId](const Lease& lease) { return lease.id == leaseId; });
}

void LeaseBook::forget(const std::uint64_t displayId) {
    for (auto& slot : records_) {
        if (slot && slot->spec.displayId == displayId) { slot.reset(); }
    }
}

void LeaseBook::forgetLease(const std::uint64_t leaseId) {
    for (auto& slot : leases_) {
        if (slot && slot->id == leaseId) { slot.reset(); }
    }
}

bool LeaseBook::leaseHasDeparting(const std::uint64_t leaseId) const {
    return std::any_of(records_.begin(), records_.end(), [leaseId](const auto& slot) {
        return slot && slot->leaseId == leaseId && slot->phase == DisplayPhase::Departing;
    });
}

ReplyStatus LeaseBook::leaseRefusal(const CreateRequest& request, const Millis now) const {
    const Lease* lease = leaseOf(request.leaseId);
    if (lease == nullptr) { return ReplyStatus::Ok; }
    const bool open = lease->expiresAt > now && !leaseHasDeparting(request.leaseId);
    return open && sameSecret(lease->capability, request.capability) ? ReplyStatus::Ok
                                                                     : ReplyStatus::LeaseNotFound;
}

ReplyStatus LeaseBook::admissionRefusal(const CreateRequest& request, const Millis now) const {
    if (recordOf(request.displayId) != nullptr) { return ReplyStatus::DisplayExists; }
    if (const ReplyStatus lease = leaseRefusal(request, now); lease != ReplyStatus::Ok) {
        return lease;
    }
    const bool shared = std::any_of(records_.begin(), records_.end(), [&request](const auto& slot) {
        return slot && sameIdentity(slot->spec, request.displayId);
    });
    return shared ? ReplyStatus::IdentityInUse : ReplyStatus::Ok;
}

bool LeaseBook::connectorBusy(const std::uint32_t connector) const {
    return std::any_of(records_.begin(), records_.end(), [connector](const auto& slot) {
        return slot && slot->spec.connectorIndex == connector;
    });
}

std::optional<std::uint32_t> LeaseBook::connectorFor(const std::uint64_t displayId) const {
    std::optional<std::uint32_t> unreserved;
    std::optional<std::uint32_t> anyFree;
    for (std::uint32_t connector = 0; connector < MAX_DISPLAYS; ++connector) {
        if (connectorBusy(connector)) { continue; }
        if (reservations_[connector] == displayId) { return connector; }
        if (!unreserved && reservations_[connector] == 0) { unreserved = connector; }
        if (!anyFree) { anyFree = connector; }
    }
    return unreserved ? unreserved : anyFree;
}

void LeaseBook::openLease(const CreateRequest& request, const Millis now) {
    if (leaseOf(request.leaseId) != nullptr) { return; }
    for (auto& slot : leases_) {
        if (slot) { continue; }
        slot = Lease{request.leaseId, request.capability, request.leaseTimeoutMs,
                     now + request.leaseTimeoutMs};
        return;
    }
}

DisplaySpec LeaseBook::specFor(const CreateRequest& request, const std::uint32_t connector) {
    DisplaySpec spec;
    spec.displayId = request.displayId;
    spec.generation = nextGeneration_++;
    spec.connectorIndex = connector;
    spec.edid = buildEdid(edidOptionsFor(request));
    spec.containerId = containerIdOf(request.displayId);
    spec.renderAdapter = request.renderAdapter;
    spec.modeCount = request.modeCount;
    spec.modes = request.modes;
    spec.hdr10 = (request.flags & CREATE_FLAG_HDR10) != 0U;
    spec.wideColor = (request.flags & CREATE_FLAG_WIDE_COLOR) != 0U || spec.hdr10;
    return spec;
}

Admission LeaseBook::create(const CreateRequest& request, const Millis now) {
    if (const ReplyStatus refusal = admissionRefusal(request, now); refusal != ReplyStatus::Ok) {
        return {refusal, std::nullopt};
    }
    const std::optional<std::uint32_t> connector = connectorFor(request.displayId);
    if (!connector) { return {ReplyStatus::TooManyDisplays, std::nullopt}; }
    std::replace(reservations_.begin(), reservations_.end(), request.displayId, std::uint64_t{0});
    reservations_[*connector] = request.displayId;
    openLease(request, now);
    for (auto& slot : records_) {
        if (slot) { continue; }
        slot = Record{request.leaseId, specFor(request, *connector), DisplayPhase::Arriving, {}, 0};
        return {ReplyStatus::Ok, slot->spec};
    }
    return {ReplyStatus::TooManyDisplays, std::nullopt};
}

void LeaseBook::arrived(const std::uint64_t displayId, const std::uint64_t generation,
                        const AdapterLuid adapter, const std::uint32_t targetId) {
    Record* record = recordOf(displayId);
    if (record == nullptr || record->spec.generation != generation ||
        record->phase != DisplayPhase::Arriving) {
        return;
    }
    record->phase = DisplayPhase::Live;
    record->adapter = adapter;
    record->targetId = targetId;
}

void LeaseBook::arrivalFailed(const std::uint64_t displayId, const std::uint64_t generation) {
    const Record* record = recordOf(displayId);
    if (record == nullptr || record->spec.generation != generation ||
        record->phase != DisplayPhase::Arriving) {
        return;
    }
    const std::uint64_t leaseId = record->leaseId;
    forget(displayId);
    dropLeaseIfUnused(leaseId);
}

void LeaseBook::departed(const std::uint64_t displayId, const std::uint64_t generation) {
    const Record* record = recordOf(displayId);
    if (record == nullptr || record->spec.generation != generation ||
        record->phase != DisplayPhase::Departing) {
        return;
    }
    const std::uint64_t leaseId = record->leaseId;
    forget(displayId);
    dropLeaseIfUnused(leaseId);
}

void LeaseBook::dropLeaseIfUnused(const std::uint64_t leaseId) {
    const bool used = std::any_of(records_.begin(), records_.end(), [leaseId](const auto& slot) {
        return slot && slot->leaseId == leaseId;
    });
    if (!used) { forgetLease(leaseId); }
}

ReplyStatus LeaseBook::remove(const RemoveRequest& request) {
    Record* record = recordOf(request.displayId);
    if (record == nullptr || record->leaseId != request.leaseId) {
        return ReplyStatus::DisplayNotFound;
    }
    record->phase = DisplayPhase::Departing;
    return ReplyStatus::Ok;
}

ReplyStatus LeaseBook::feed(const FeedRequest& request, const Millis now) {
    Lease* lease = leaseOf(request.leaseId);
    if (lease == nullptr || lease->expiresAt <= now) { return ReplyStatus::LeaseNotFound; }
    lease->timeoutMs = request.leaseTimeoutMs;
    lease->expiresAt = now + request.leaseTimeoutMs;
    return ReplyStatus::Ok;
}

void LeaseBook::departLease(const std::uint64_t leaseId) {
    for (auto& slot : records_) {
        if (slot && slot->leaseId == leaseId) { slot->phase = DisplayPhase::Departing; }
    }
    forgetLease(leaseId);
}

ReplyStatus LeaseBook::release(const ReleaseRequest& request) {
    if (leaseOf(request.leaseId) == nullptr) { return ReplyStatus::LeaseNotFound; }
    departLease(request.leaseId);
    return ReplyStatus::Ok;
}

void LeaseBook::expire(const Millis now) {
    for (const auto& lease : leases_) {
        if (lease && lease->expiresAt <= now) { departLease(lease->id); }
    }
}

Reclaimed LeaseBook::reclaim(const ReclaimRequest& request, const Millis now) {
    const Record* record = recordOf(request.displayId);
    if (record == nullptr || record->phase != DisplayPhase::Live) {
        return {ReplyStatus::LeaseNotFound, {}};
    }
    const std::uint64_t oldLeaseId = record->leaseId;
    Lease* lease = leaseOf(oldLeaseId);
    if (lease == nullptr || lease->expiresAt <= now || leaseHasDeparting(oldLeaseId) ||
        !sameSecret(lease->capability, request.capability) ||
        leaseOf(request.newLeaseId) != nullptr) {
        return {ReplyStatus::LeaseNotFound, {}};
    }
    for (auto& slot : records_) {
        if (slot && slot->leaseId == oldLeaseId) { slot->leaseId = request.newLeaseId; }
    }
    *lease = Lease{request.newLeaseId, request.capability, request.leaseTimeoutMs,
                   now + request.leaseTimeoutMs};
    return {ReplyStatus::Ok, describe(request.displayId)};
}

std::vector<Departure> LeaseBook::departures() const {
    std::vector<Departure> due;
    for (const auto& slot : records_) {
        if (slot && slot->phase == DisplayPhase::Departing) {
            due.push_back({slot->spec.displayId, slot->spec.generation});
        }
    }
    return due;
}

DisplayReply LeaseBook::describe(const std::uint64_t displayId) const {
    DisplayReply reply;
    const Record* record = recordOf(displayId);
    if (record == nullptr) {
        reply.header.status = wire(ReplyStatus::DisplayNotFound);
        return reply;
    }
    const Lease* lease = leaseOf(record->leaseId);
    reply.leaseId = record->leaseId;
    reply.displayId = displayId;
    reply.adapter = record->adapter;
    reply.targetId = record->targetId;
    reply.connectorIndex = record->spec.connectorIndex;
    reply.leaseTimeoutMs = lease != nullptr ? lease->timeoutMs : 0;
    return reply;
}

FrameAccess LeaseBook::frameAccess(const std::uint64_t leaseId, const std::uint64_t displayId,
                                   const Capability& capability, const Millis now) const {
    const Record* record = recordOf(displayId);
    if (record == nullptr || record->phase != DisplayPhase::Live) {
        return {ReplyStatus::DisplayNotFound, 0};
    }
    if (record->leaseId != leaseId) { return {ReplyStatus::NotOwner, 0}; }
    const Lease* lease = leaseOf(leaseId);
    if (lease == nullptr || lease->expiresAt <= now) { return {ReplyStatus::LeaseNotFound, 0}; }
    if (!sameSecret(lease->capability, capability)) { return {ReplyStatus::NotOwner, 0}; }
    return {ReplyStatus::Ok, record->spec.connectorIndex};
}

QueryReply LeaseBook::query() const {
    QueryReply reply;
    for (const auto& slot : records_) {
        if (!slot) { continue; }
        reply.displays[reply.count++] =
            DisplayState{slot->spec.displayId,      slot->adapter,     slot->targetId,
                         slot->spec.connectorIndex, wire(slot->phase), slot->spec.modes[0]};
    }
    return reply;
}

} // namespace satdisplay
