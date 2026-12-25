// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure run planner for Windows UDP Segmentation Offload (USO): groups runs of
// equal-size datagrams (plus an optional shorter tail datagram) bound for the
// same destination so UdpMediaSocket::send() can hand them to WSASendMsg in one
// call. Free of Win32 headers so every CI platform tests it.
#pragma once

#include "core/screen/media_socket_port.h"

#include <algorithm>
#include <cstddef>
#include <span>

namespace satellite::screen {

struct UdpSendRun {
    size_t count = 0;
    size_t segmentSize = 0;
    size_t totalBytes = 0;
};

inline UdpSendRun planUdpSendRun(std::span<const OutgoingDatagram> run, size_t startIndex,
                                 size_t maxSegments, size_t maxTotalBytes) noexcept {
    UdpSendRun out;
    if (startIndex >= run.size() || maxSegments == 0) return out;
    const auto tail = run.subspan(startIndex);
    const OutgoingDatagram& first = tail[0];
    const size_t segSize = first.bytes.size();
    if (segSize == 0 || segSize > maxTotalBytes) return out;

    out.count = 1;
    out.segmentSize = segSize;
    out.totalBytes = segSize;

    const size_t limit = std::min(tail.size(), maxSegments);
    for (size_t i = 1; i < limit; ++i) {
        const OutgoingDatagram& next = tail[i];
        const size_t nextSize = next.bytes.size();
        if (next.to != first.to) break;
        if (nextSize == 0 || nextSize > segSize) break;
        if (out.totalBytes + nextSize > maxTotalBytes) break;
        out.totalBytes += nextSize;
        ++out.count;
        // USO allows only the final segment of a coalesced send to be shorter.
        if (nextSize < segSize) break;
    }
    return out;
}

} // namespace satellite::screen
