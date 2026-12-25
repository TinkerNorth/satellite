// SPDX-License-Identifier: LGPL-3.0-or-later

// The one UDP socket of the media lane, as the two lane threads use it.
#pragma once

#include "core/screen/media_address.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace satellite::screen {

struct OutgoingDatagram {
    MediaAddress to;
    std::span<const uint8_t> bytes;
};

struct SendOutcome {
    size_t taken = 0;  // datagrams from the front that are done with, sent or failed
    size_t failed = 0; // of those, the ones the system refused for good
    bool full = false; // the socket has no room now; the rest can be tried again
};

enum class ReceiveOutcome : uint8_t {
    Datagram,
    Nothing, // an error that passes
    Closing, // stopReceiving was called: there will be nothing more
};

struct IncomingDatagram {
    MediaAddress from;
    size_t bytes = 0; // a longer datagram than the buffer is reported as longer
};

class IMediaSocket {
  public:
    virtual ~IMediaSocket() = default;

    // Binds the port on every IPv4 address, with don't-fragment and, where a program may
    // set it on a socket, the lane's DSCP class. 0 lets the system choose. False with a
    // reason for the log when the port cannot be had. Control thread.
    virtual bool open(uint16_t port, std::string& error) = 0;
    // 0 while closed. Any thread.
    virtual uint16_t port() const noexcept = 0;
    // Makes a blocked receive return Closing. Any thread but the receiving one.
    virtual void stopReceiving() = 0;
    // After both lane threads are gone. Control thread.
    virtual void close() = 0;

    // Blocks in the system until there is something to say. Receive thread; takes
    // no lock and allocates nothing.
    virtual ReceiveOutcome receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept = 0;
    // Offers a run of datagrams in order and never waits for room. A batch, so an
    // implementation may hand the system many at once. Send thread; takes no lock
    // and allocates nothing.
    virtual SendOutcome send(std::span<const OutgoingDatagram> run) noexcept = 0;

    // After a send that was full: waits in the system until there may be room, no
    // longer than `limit`. True when there may be. Send thread.
    virtual bool waitForRoom(std::chrono::microseconds limit) noexcept = 0;
    // What the system took and has not handed to the network yet, by its own count,
    // which may include what a datagram costs it. Nothing where it keeps no count.
    // Send thread.
    virtual std::optional<size_t> unsentBytes() const noexcept = 0;
    // The proven addresses of the streams there are, each time they change: for a system
    // that marks datagrams by where they go. Control thread; it may take its time.
    virtual void setDestinations(std::span<const MediaAddress> to) = 0;
    // Asks for room for so many bytes. The system decides. Send thread.
    virtual void setSendBuffer(size_t bytes) noexcept = 0;
    // What the system says the room is; 0 while closed. Any thread.
    virtual size_t sendBufferBytes() const noexcept = 0;
};

} // namespace satellite::screen
