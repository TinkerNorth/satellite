// SPDX-License-Identifier: LGPL-3.0-or-later

// Hoisted verbatim from the triplicated platform crypto.cpp files (D11).
// Two deliberate unifications, both taking the strictest of the three copies:
//   - randomDigits uses randombytes_uniform (Windows copy; rejection-sampled,
//     no modulo bias) instead of the POSIX copies' `byte % 10`.
//   - hexDecode uses explicit nibble parsing (Windows copy) instead of the
//     POSIX copies' sscanf("%02x"), which silently accepted some malformed
//     hex (e.g. "0g" as 0x00) instead of rejecting it.
// The backdateClockForTest seam (previously macOS-only) is now available
// to every platform's test build.
#include "pin_rotation.h"
#include "core/tracked_mutex.h"
#include "core/bits.h"

#include <sodium.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace bits = satellite::bits;

std::string randomHex(int bytes) {
    if (bytes <= 0) return {};
    std::vector<uint8_t> raw(static_cast<size_t>(bytes));
    randombytes_buf(raw.data(), raw.size());
    return hexEncode(raw.data(), raw.size());
}

std::string randomDigits(int n) {
    std::string out;
    // randombytes_uniform is rejection-sampled: no modulo bias (unlike % 10).
    for (int i = 0; i < n; i++) out += static_cast<char>('0' + randombytes_uniform(10));
    return out;
}

static constexpr int PIN_PAIRED_HOLD_SEC = 5;
static constexpr auto PIN_ROTATE_PERIOD = std::chrono::minutes(5);
// Burn both PINs after this many wrong guesses; otherwise the 4-digit space is
// online-brute-forceable within the rotation period.
static constexpr int PIN_MAX_FAILS = 5;

void PinRotation::resetLocked() {
    current_ = randomDigits(4);
    previous_.clear();
    rotateAt_ = std::chrono::steady_clock::now() + PIN_ROTATE_PERIOD;
    failCount_ = 0;
}

void PinRotation::rotateIfDueLocked() {
    const auto now = std::chrono::steady_clock::now();
    if (current_.empty()) {
        resetLocked();
        return;
    }
    if (now < rotateAt_) return;
    previous_ = (now - rotateAt_ < PIN_ROTATE_PERIOD) ? current_ : std::string();
    current_ = randomDigits(4);
    rotateAt_ = now + PIN_ROTATE_PERIOD;
    failCount_ = 0;
}

// Constant-time compare so timing can't leak how many leading digits matched.
// sodium_memcmp needs equal lengths, so it is gated on size first.
static bool pinMatches(const std::string& pin, const std::string& candidate) {
    return !candidate.empty() && pin.size() == candidate.size() &&
           sodium_memcmp(pin.data(), candidate.data(), candidate.size()) == 0;
}

bool PinRotation::verify(const std::string& pin) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    rotateIfDueLocked();
    const bool okCurrent = pinMatches(pin, current_);
    const bool okPrevious = pinMatches(pin, previous_);
    if (okCurrent || okPrevious) {
        resetLocked();
        pairedAt_ = std::chrono::steady_clock::now();
        pairedValid_ = true;
        return true;
    }
    if (++failCount_ >= PIN_MAX_FAILS) resetLocked();
    return false;
}

#ifdef SATELLITE_BUILD_TESTS
void PinRotation::backdateClockForTest(int seconds) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    rotateAt_ -= std::chrono::seconds(seconds);
    pairedAt_ -= std::chrono::seconds(seconds);
}
#endif

PinSnapshot PinRotation::snapshot() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    rotateIfDueLocked();
    const auto now = std::chrono::steady_clock::now();
    PinSnapshot s;
    s.currentPin = current_;
    s.previousPin = previous_;
    const auto rem = std::chrono::duration_cast<std::chrono::seconds>(rotateAt_ - now).count();
    s.secondsRemaining = rem < 0 ? 0 : static_cast<int>(rem);
    // Flash PinPaired briefly after a pair so the dashboard doesn't stick on it.
    const bool recentlyPaired =
        pairedValid_ && now - pairedAt_ <= std::chrono::seconds(PIN_PAIRED_HOLD_SEC);
    s.state = recentlyPaired ? PinState::PinPaired : PinState::PinActive;
    return s;
}

static int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hexDecode(const std::string& hex, uint8_t* out, size_t outLen) {
    if (hex.size() != outLen * 2) return false;
    for (size_t i = 0; i < outLen; i++) {
        int hi = hexNibble(hex[i * 2]);
        int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = bits::fromNibbles(static_cast<uint8_t>(hi), static_cast<uint8_t>(lo));
    }
    return true;
}

bool sodiumInit() {
    return sodium_init() >= 0; // 0 = first init, 1 = already initialized; both OK
}

void generateKeyPair(uint8_t pk[32], uint8_t sk[32]) { crypto_kx_keypair(pk, sk); }

bool computeSharedKey(uint8_t sharedKey[32], const uint8_t clientPk[32], const uint8_t serverSk[32],
                      const uint8_t serverPk[32]) {
    uint8_t rx[32], tx[32];
    if (crypto_kx_server_session_keys(rx, tx, serverPk, serverSk, clientPk) != 0) return false;
    // Symmetric: both directions key off rx, so the client's tx matches.
    memcpy(sharedKey, rx, 32);
    return true;
}

uint32_t generateToken() {
    uint32_t token = 0;
    randombytes_buf(&token, sizeof(token));
    while (token == 0) randombytes_buf(&token, sizeof(token)); // 0 is reserved for "no token"
    return token;
}
