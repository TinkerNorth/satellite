// SPDX-License-Identifier: MIT
#pragma once

#include "core/edid.h"
#include "core/identity.h"
#include "core/screen/satdisplay_protocol.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satdisplay {

using Millis = std::uint64_t;

using Reservations = std::array<std::uint64_t, MAX_DISPLAYS>;

inline constexpr std::size_t RESERVATION_BYTES = MAX_DISPLAYS * sizeof(std::uint64_t);
inline constexpr std::size_t LEGACY_V11_RESERVATION_BYTES =
    LEGACY_V11_MAX_DISPLAYS * sizeof(std::uint64_t);
std::array<std::uint8_t, RESERVATION_BYTES> reservationBytes(const Reservations& reservations);
// Accepts both Protocol 1.2 (64 B, 8 slots) and legacy Protocol 1.1 (32 B, 4 slots zero-padded).
std::optional<Reservations> reservationsFrom(std::span<const std::uint8_t> bytes);

struct DisplaySpec {
    std::uint64_t displayId{};
    std::uint64_t generation{};
    std::uint32_t connectorIndex{};
    Edid edid{};
    Guid containerId{};
    AdapterLuid renderAdapter{};
    std::uint32_t modeCount{};
    std::array<WireMode, MAX_MODES> modes{};
    bool hdr10{false};
    bool wideColor{false};
};

struct Departure {
    std::uint64_t displayId{};
    std::uint64_t generation{};

    friend bool operator==(const Departure&, const Departure&) = default;
};

struct Admission {
    ReplyStatus status{ReplyStatus::Ok};
    std::optional<DisplaySpec> arrive;
};

struct Reclaimed {
    ReplyStatus status{ReplyStatus::Ok};
    DisplayReply reply;
};

struct FrameAccess {
    ReplyStatus status{ReplyStatus::Ok};
    std::uint32_t connectorIndex{};
};

class LeaseBook {
  public:
    explicit LeaseBook(const Reservations& reservations);

    Admission create(const CreateRequest& request, Millis now);
    ReplyStatus remove(const RemoveRequest& request);
    ReplyStatus feed(const FeedRequest& request, Millis now);
    ReplyStatus release(const ReleaseRequest& request);
    Reclaimed reclaim(const ReclaimRequest& request, Millis now);
    QueryReply query() const;

    FrameAccess frameAccess(std::uint64_t leaseId, std::uint64_t displayId,
                            const Capability& capability, Millis now) const;

    void arrived(std::uint64_t displayId, std::uint64_t generation, AdapterLuid adapter,
                 std::uint32_t targetId);
    void arrivalFailed(std::uint64_t displayId, std::uint64_t generation);
    void departed(std::uint64_t displayId, std::uint64_t generation);

    void expire(Millis now);
    std::vector<Departure> departures() const;
    DisplayReply describe(std::uint64_t displayId) const;
    const Reservations& reservations() const { return reservations_; }

  private:
    struct Record {
        std::uint64_t leaseId{};
        DisplaySpec spec;
        DisplayPhase phase{DisplayPhase::Arriving};
        AdapterLuid adapter{};
        std::uint32_t targetId{};
    };

    struct Lease {
        std::uint64_t id{};
        Capability capability{};
        std::uint32_t timeoutMs{};
        Millis expiresAt{};
    };

    Record* recordOf(std::uint64_t displayId);
    const Record* recordOf(std::uint64_t displayId) const;
    Lease* leaseOf(std::uint64_t leaseId);
    const Lease* leaseOf(std::uint64_t leaseId) const;
    void forget(std::uint64_t displayId);
    void forgetLease(std::uint64_t leaseId);
    ReplyStatus leaseRefusal(const CreateRequest& request, Millis now) const;
    ReplyStatus admissionRefusal(const CreateRequest& request, Millis now) const;
    std::optional<std::uint32_t> connectorFor(std::uint64_t displayId) const;
    bool connectorBusy(std::uint32_t connector) const;
    bool leaseHasDeparting(std::uint64_t leaseId) const;
    void openLease(const CreateRequest& request, Millis now);
    DisplaySpec specFor(const CreateRequest& request, std::uint32_t connector);
    void departLease(std::uint64_t leaseId);
    void dropLeaseIfUnused(std::uint64_t leaseId);

    std::array<std::optional<Record>, MAX_DISPLAYS> records_{};
    std::array<std::optional<Lease>, MAX_DISPLAYS> leases_{};
    Reservations reservations_{};
    std::uint64_t nextGeneration_{1};
};

} // namespace satdisplay
