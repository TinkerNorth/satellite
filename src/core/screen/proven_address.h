// SPDX-License-Identifier: LGPL-3.0-or-later

// Where a stream may send (docs/contract.md, "The proven address"). An address is
// proven by answering a PROBE that was sent to it; to any other the host sends an
// unpadded PROBE and nothing else. Pure, and of one size whatever arrives: time comes
// in with each call, as microseconds of the host's stream clock.
#pragma once

#include "core/screen/media_address.h"
#include "core/screen/media_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

inline constexpr size_t UNPADDED_PROBE_BYTES = MEDIA_OVERHEAD_BYTES + PROBE_MIN_BYTES;

class ProvenAddress {
  public:
    static constexpr uint64_t TOKEN_LASTS_US = 2'000'000;
    static constexpr uint64_t PROBE_EVERY_US = 50'000;

    // `offered`: where the PUT came from. The PUT's own connection vouches for it, so
    // it is knocked at unasked.
    explicit ProvenAddress(const MediaAddress& offered) noexcept : offered_(offered) {}

    const MediaAddress& offered() const noexcept { return offered_; }
    const std::optional<MediaAddress>& proven() const noexcept { return proven_; }

    // An authenticated datagram of so many bytes. True when its address is to be
    // answered with one unpadded PROBE, which has to be sent then.
    bool onDatagram(const MediaAddress& from, size_t bytes, uint64_t nowUs) noexcept;

    void onProbeSent(const MediaAddress& to, const ProbeMessage& probe, size_t datagramBytes,
                     uint64_t nowUs) noexcept;

    // What a PROBE_ACK that holds is worth; nothing for any other.
    struct Proof {
        bool moved = false;         // `from` is the proven address now and was not before
        uint16_t probeId = 0;       // of the PROBE it answers
        uint16_t datagramBytes = 0; // that arrived whole; never more than were sent
        uint32_t tookUs = 0;        // from the PROBE to its answer
    };
    std::optional<Proof> onProbeAck(const MediaAddress& from, const ProbeAckMessage& ack,
                                    uint64_t nowUs) noexcept;

  private:
    struct Token {
        ProbeToken value{};
        MediaAddress to;
        uint64_t sentUs = 0;
        uint16_t probeId = 0;
        uint16_t datagramBytes = 0;
        bool open = false;
    };
    // The newest address that is not the proven one, and the bytes each way.
    struct Other {
        MediaAddress address;
        uint64_t cameBytes = 0;
        uint64_t wentBytes = 0;
    };
    // Every PROBE that can be answered still: a knock every 50 ms and an answer every
    // 50 ms, for as long as a token lasts, and two series of path probes.
    static constexpr size_t TOKENS = 2 * TOKEN_LASTS_US / PROBE_EVERY_US + 2 + size_t{2} * 4;

    MediaAddress offered_;
    std::optional<MediaAddress> proven_;
    std::optional<Other> other_;
    std::optional<uint64_t> answeredUs_;
    std::array<Token, TOKENS> tokens_{};
    size_t nextToken_ = 0;
};

} // namespace satellite::screen
