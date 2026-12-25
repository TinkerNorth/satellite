// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure run planner for Windows UDP Segmentation Offload (USO): groups runs of
// equal-size datagrams (plus an optional shorter tail datagram) bound for the
// same destination so UdpMediaSocket::send() can hand them to WSASendMsg in one
// call. Free of Win32 headers so every CI platform tests it.
#pragma once

#include "core/screen/media_socket_port.h"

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
    const OutgoingDatagram& first = run[startIndex];
    const size_t segSize = first.bytes.size();
    if (segSize == 0 || segSize > maxTotalBytes) return out;

    out.count = 1;
    out.segmentSize = segSize;
    out.totalBytes = segSize;

    for (size_t i = startIndex + 1; i < run.size() && out.count < maxSegments; ++i) {
        const OutgoingDatagram& next = run[i];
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
