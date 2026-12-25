// SPDX-License-Identifier: LGPL-3.0-or-later

// ICE-lite peer selection and RFC 7675 consent freshness for one Cast WebRTC session.
// Pure and allocation-free so it can run directly on the screen's hot threads.
#pragma once

#include "core/cast/stun_wire.h"
#include "core/screen/media_address.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace satellite::cast {

class IceLite {
  public:
    // RFC 7675 §5.1: consent expires after 30 s without a valid check.
    static constexpr uint64_t CONSENT_TIMEOUT_US = 30'000'000;
    static constexpr size_t MAX_CREDENTIAL_BYTES = 256;

    IceLite() noexcept = default;
    IceLite(std::string_view localUfrag, std::string_view localPwd,
            std::string_view remoteUfrag) noexcept;

    struct Outcome {
        bool valid = false;
        bool nominatedChanged = false;
        size_t responseBytes = 0;
    };

    Outcome onBindingRequest(std::span<const uint8_t> datagram, const screen::MediaAddress& from,
                             uint64_t nowUs, std::span<uint8_t> responseOut) noexcept;

    std::optional<screen::MediaAddress> nominated() const noexcept { return nominated_; }
    bool acceptsPeer(const screen::MediaAddress& from) const noexcept {
        return nominated_.has_value() && *nominated_ == from;
    }
    bool consentExpired(uint64_t nowUs) const noexcept;
    std::optional<uint64_t> consentDeadlineUs() const noexcept;

    std::string_view expectedUsername() const noexcept {
        return {expectedUsername_.data(), expectedUsernameLen_};
    }
    std::string_view localPassword() const noexcept { return {localPwd_.data(), localPwdLen_}; }

  private:
    std::array<char, MAX_CREDENTIAL_BYTES * 2 + 1> expectedUsername_{};
    size_t expectedUsernameLen_ = 0;
    std::array<char, MAX_CREDENTIAL_BYTES> localPwd_{};
    size_t localPwdLen_ = 0;
    std::optional<screen::MediaAddress> nominated_;
    std::optional<uint64_t> lastValidCheckUs_;
};

} // namespace satellite::cast
