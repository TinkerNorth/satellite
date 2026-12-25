// SPDX-License-Identifier: LGPL-3.0-or-later

// The link to a Cast device: TLS to one of its addresses, whole messages out and in. One
// thread drives it, and nothing here waits. It does not say who is at the other end: that
// is proven on it afterwards (net/cast_device_auth.h), before anything else is said.
#pragma once

#include "core/cast/cast_clock.h"
#include "core/cast/cast_message.h"
#include "net/net_compat.h"
#include "net/openssl_handles.h"
#include "net/socket_wait.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace satellite::cast {

class CastLink {
  public:
    CastLink();
    ~CastLink();
    CastLink(const CastLink&) = delete;
    CastLink& operator=(const CastLink&) = delete;

    // To the first of these that answers, network order. Each gets a few seconds while
    // another is left, and the last one all it wants.
    void open(std::vector<uint32_t> addresses, uint16_t port, TimeMs now);
    void close();

    bool isOpen() const noexcept { return stage_ == Stage::Open; }
    bool isLost() const noexcept { return stage_ == Stage::Lost; } // or was never made
    // True when OpenSSL holds decrypted or buffered TLS bytes not yet drained by receive().
    bool hasPending() const noexcept {
        return isOpen() && tls_ && SSL_has_pending(tls_.get()) != 0;
    }
    // The TLS certificate the device showed on this link, as DER; from when it is open.
    const Bytes& certificate() const noexcept { return certificate_; }
    // This PC's own address on it, network order: where the device can reach this PC.
    uint32_t ownAddress() const noexcept { return ownAddress_; }

    // What it waits for, and until when.
    std::optional<net::SocketWatch> watch() const;
    TimeMs wakeAt() const noexcept { return nextAt_; }

    // Goes as far as it can now. What it heard comes before that the link was lost.
    std::vector<CastMessage> goOn(TimeMs now);
    void say(const CastMessage& message);

  private:
    enum class Stage : uint8_t { Closed, Connecting, Securing, Open, Lost };

    bool trying() const noexcept {
        return stage_ == Stage::Connecting || stage_ == Stage::Securing;
    }
    void tryNext(TimeMs now);
    bool connectTo(uint32_t address);
    bool finishConnecting();
    bool secure();
    bool hasToWait(int result);
    void flush();
    std::vector<CastMessage> receive();
    void drop();

    net::SslContextHandle context_;
    net::SslHandle tls_;
    SOCKET socket_ = INVALID_SOCKET;
    Stage stage_ = Stage::Closed;

    std::vector<uint32_t> addresses_;
    size_t next_ = 0;
    uint16_t port_ = 0;
    TimeMs nextAt_ = NEVER;

    Bytes certificate_;
    uint32_t ownAddress_ = 0;
    Bytes out_; // said, and not yet on its way
    FrameReader frames_;
    bool wantsRoom_ = false; // TLS waits to write, not to read
};

} // namespace satellite::cast
