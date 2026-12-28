// SPDX-License-Identifier: LGPL-3.0-or-later
// Fuzz target for RFC 4960 / RFC 3758 / RFC 8832 SCTP DataChannel codec.
// Exercises CRC-32C verification, chunk parsing (INIT, COOKIE-ECHO, DATA, SACK,
// HEARTBEAT, FORWARD-TSN, DCEP), reassembly, and outbound emission without crashes
// or out-of-bounds reads on arbitrary datagrams.
#include "core/cast/sctp_codec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) return 0;

    // 1. Direct CRC-32C / raw packet ingestion (rejects invalid checksums fast).
    (void)satellite::cast::crc32c(data, size);
    (void)satellite::cast::verifySctpChecksum(data, size);

    satellite::cast::SctpAssociation assoc;
    assoc.onInboundPacket(data, size, 1000ULL);

    // 2. Also exercise post-checksum chunk parser by stamping a valid Castagnoli
    // CRC-32C onto a bounded copy of the fuzz input.
    if (size >= satellite::cast::SCTP_COMMON_HEADER_BYTES &&
        size <= satellite::cast::SCTP_MAX_DATAGRAM_BYTES) {
        std::vector<uint8_t> copy(data, data + size);
        // Set destination port to match default 5000 so port filter passes.
        copy[2] = 0x13U;
        copy[3] = 0x88U;
        satellite::cast::stampSctpChecksum(copy.data(), copy.size());
        assoc.onInboundPacket(copy.data(), copy.size(), 2000ULL);

        satellite::cast::SctpDatagram out{};
        for (int i = 0; i < 4 && assoc.pollOutboundPacket(2500ULL, out); ++i) {}

        satellite::cast::SctpMessageMeta meta{};
        std::array<uint8_t, 512> msg{};
        size_t msgLen = 0;
        for (int i = 0; i < 4 && assoc.pollInboundMessage(meta, msg.data(), msg.size(), msgLen);
             ++i) {}
    }
    return 0;
}
