// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room RFC 6762 / 6763 mDNS record builder & opt-in advertiser for
// `_nvstream._tcp.local.`. Active ONLY when `gamestreamHost == true`.
#pragma once

#include "gamestream/gs_types.h"
#include "net/mdns_protocol.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace satellite::gamestream {

struct NvStreamMdnsInputs {
    std::string instanceName = "Satellite";
    std::string hostLabel = "satellite";
    uint16_t httpPort = DEFAULT_HTTP_PORT;
    const uint8_t* ipv4 = nullptr; // optional 4-byte network-order IPv4
    bool goodbye = false;          // true -> TTL=0 retraction
};

// True iff the parsed mDNS question asks for `_nvstream._tcp.local.` (PTR/ANY)
// or for this host's instance / host FQDN.
bool questionMatchesNvStream(const mdns::Question& question, const std::string& instanceFqdn,
                             const std::string& hostFqdn);

// Encodes PTR + SRV + TXT (+ optional A) for `_nvstream._tcp.local.`.
// Returns bytes written, or 0 if `outCap` is too small.
size_t encodeNvStreamResponse(uint8_t* out, size_t outCap, uint16_t txId,
                              const NvStreamMdnsInputs& inputs);

size_t encodeNvStreamAnnouncement(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs);

size_t encodeNvStreamGoodbye(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs);

// Opt-in mDNS advertiser for `_nvstream._tcp.local.`, routed through the
// shared mDNS responder socket (`net/mdns_responder`) so it inherits
// `networkInterface`, `IP_MULTICAST_TTL=255`, and `mdns_rejoin`.
class GameStreamMdnsAdvertiser {
  public:
    GameStreamMdnsAdvertiser() = default;
    ~GameStreamMdnsAdvertiser();
    GameStreamMdnsAdvertiser(const GameStreamMdnsAdvertiser&) = delete;
    GameStreamMdnsAdvertiser& operator=(const GameStreamMdnsAdvertiser&) = delete;

    bool start(const std::string& instanceName, const std::string& hostLabel, uint16_t httpPort,
               std::array<uint8_t, 4> ipv4, bool hasIpv4);
    void stop();
    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }

  private:
    std::atomic<bool> running_{false};
};

} // namespace satellite::gamestream
