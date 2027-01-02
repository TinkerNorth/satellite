// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardened pairing state machine + crypto helpers:
//   - Explicit operator-opened 120 s pairing window (closed by default).
//   - Strict 1-guess PIN burn + per-IP & global exponential backoff (2..60 s).
//   - Optional 6-digit PIN mode, single-use 128-bit QR secret, and SPAKE2+
//     (`spake2plus-x25519`) key agreement over libsodium Ristretto255.
#include "pin_rotation.h"
#include "core/bits.h"
#include "core/tracked_mutex.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace bits = satellite::bits;

namespace {

constexpr int PIN_PAIRED_HOLD_SEC = 5;
constexpr auto PIN_WINDOW_DURATION = std::chrono::seconds(PinRotation::WINDOW_DURATION_SEC);
constexpr const char* PAKE_SUITE_V7 = "spake2plus-x25519";

using satellite::SecretArray;
using satellite::SecretBytes;
using satellite::SecretText;

// Constant-time compare so timing cannot leak how many leading characters matched.
bool constantTimeEqual(std::string_view a, std::string_view b) noexcept {
    return !b.empty() && a.size() == b.size() && sodium_memcmp(a.data(), b.data(), b.size()) == 0;
}

void hashToPoint(const char* label, uint8_t outPoint[crypto_core_ristretto255_BYTES]) {
    SecretArray<crypto_core_ristretto255_HASHBYTES> h;
    crypto_generichash(h.data(), h.size(), reinterpret_cast<const unsigned char*>(label),
                       std::strlen(label), nullptr, 0);
    crypto_core_ristretto255_from_hash(outPoint, h.data());
}

void derivePasswordScalar(std::string_view pin, const std::string& channelBinding,
                          uint8_t outScalar[crypto_core_ristretto255_SCALARBYTES]) {
    crypto_generichash_state st;
    SecretArray<crypto_core_ristretto255_HASHBYTES> h;
    crypto_generichash_init(&st, nullptr, 0, h.size());
    static constexpr char DOMAIN_SEP[] = "satellite-spake2plus-v7-w:";
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(DOMAIN_SEP),
                              sizeof(DOMAIN_SEP) - 1);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(pin.data()), pin.size());
    const uint8_t sep = 0x1FU;
    crypto_generichash_update(&st, &sep, 1);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(channelBinding.data()),
                              channelBinding.size());
    crypto_generichash_final(&st, h.data(), h.size());
    crypto_core_ristretto255_scalar_reduce(outScalar, h.data());
}

void derivePakeKeys(const uint8_t z[crypto_core_ristretto255_BYTES],
                    const uint8_t msg1[crypto_core_ristretto255_BYTES],
                    const uint8_t msg2[crypto_core_ristretto255_BYTES],
                    const std::string& channelBinding, uint8_t outSharedKey[CRYPTO_KEY_SIZE],
                    uint8_t outServerConfirm[32], uint8_t outClientConfirm[32]) {
    SecretArray<32> transcript;
    crypto_generichash_state st;
    crypto_generichash_init(&st, nullptr, 0, transcript.size());
    static constexpr char DOMAIN_T[] = "satellite-spake2plus-v7-transcript:";
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(DOMAIN_T),
                              sizeof(DOMAIN_T) - 1);
    crypto_generichash_update(&st, z, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, msg1, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, msg2, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(channelBinding.data()),
                              channelBinding.size());
    crypto_generichash_final(&st, transcript.data(), transcript.size());

    crypto_auth_hmacsha256_state h1;
    crypto_auth_hmacsha256_init(&h1, transcript.data(), transcript.size());
    static constexpr char LABEL_KEY[] = "satellite-pake-v7-key";
    crypto_auth_hmacsha256_update(&h1, reinterpret_cast<const unsigned char*>(LABEL_KEY),
                                  sizeof(LABEL_KEY) - 1);
    crypto_auth_hmacsha256_final(&h1, outSharedKey);

    crypto_auth_hmacsha256_state h2;
    crypto_auth_hmacsha256_init(&h2, outSharedKey, CRYPTO_KEY_SIZE);
    static constexpr char LABEL_CONFIRM[] = "satellite-pake-v7-server-confirm";
    crypto_auth_hmacsha256_update(&h2, reinterpret_cast<const unsigned char*>(LABEL_CONFIRM),
                                  sizeof(LABEL_CONFIRM) - 1);
    crypto_auth_hmacsha256_update(&h2, transcript.data(), transcript.size());
    crypto_auth_hmacsha256_final(&h2, outServerConfirm);

    crypto_auth_hmacsha256_state h3;
    crypto_auth_hmacsha256_init(&h3, outSharedKey, CRYPTO_KEY_SIZE);
    static constexpr char LABEL_CLIENT_CONFIRM[] = "satellite-pake-v7-client-confirm";
    crypto_auth_hmacsha256_update(&h3, reinterpret_cast<const unsigned char*>(LABEL_CLIENT_CONFIRM),
                                  sizeof(LABEL_CLIENT_CONFIRM) - 1);
    crypto_auth_hmacsha256_update(&h3, transcript.data(), transcript.size());
    crypto_auth_hmacsha256_final(&h3, outClientConfirm);
}

} // namespace

std::string randomHex(int bytes) {
    if (bytes <= 0) return {};
    SecretBytes raw(static_cast<size_t>(bytes));
    randombytes_buf(raw.data(), raw.size());
    return hexEncode(raw.data(), raw.size());
}

std::string randomDigits(int n) {
    std::string out;
    // randombytes_uniform is rejection-sampled: no modulo bias (unlike % 10).
    for (int i = 0; i < n; i++) out += static_cast<char>('0' + randombytes_uniform(10));
    return out;
}

SecretText randomSecretHex(int bytes) {
    if (bytes <= 0) return {};
    SecretBytes raw(static_cast<size_t>(bytes));
    randombytes_buf(raw.data(), raw.size());
    return satellite::hexEncodeSecret(raw.data(), raw.size());
}

SecretText randomSecretDigits(int n) {
    SecretText out;
    if (n <= 0) return out;
    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        out.push_back(static_cast<char>('0' + randombytes_uniform(10)));
    }
    return out;
}

void PinRotation::clearSecretsLocked() noexcept {
    current_.clear();
    qrSecret_.clear();
    pendingPake_.clear();
}

void PinRotation::expireIfDueLocked(std::chrono::steady_clock::time_point now) {
    if (windowOpen_ && now >= windowExpiresAt_) {
        windowOpen_ = false;
        clearSecretsLocked();
    }
    prunePendingPakeLocked(now);
}

void PinRotation::prunePendingPakeLocked(std::chrono::steady_clock::time_point now) {
    pendingPake_.erase(
        std::remove_if(pendingPake_.begin(), pendingPake_.end(),
                       [now](const PendingPakeEntry& e) { return now >= e.expiresAt; }),
        pendingPake_.end());
}

size_t PinRotation::forgetDevice(std::string_view deviceId) {
    if (deviceId.empty()) return 0U;
    std::lock_guard<TrackedMutex> lk(mtx_);
    const size_t before = pendingPake_.size();
    pendingPake_.erase(
        std::remove_if(pendingPake_.begin(), pendingPake_.end(),
                       [deviceId](const PendingPakeEntry& e) { return e.deviceId == deviceId; }),
        pendingPake_.end());
    return before - pendingPake_.size();
}

int PinRotation::recordFailureAndBurnLocked(const std::string& clientIP,
                                            std::chrono::steady_clock::time_point now) {
    // 1-guess burn: immediately invalidate the active PIN, QR secret, and any
    // pending SPAKE2+ handshake sessions tied to it.
    windowOpen_ = false;
    burned_ = true;
    clearSecretsLocked();
    return backoff_.recordFailure(clientIP, now);
}

void PinRotation::recordSuccessLocked(const std::string& clientIP,
                                      std::chrono::steady_clock::time_point now) {
    windowOpen_ = false;
    burned_ = false;
    clearSecretsLocked();
    pairedAt_ = now;
    pairedValid_ = true;
    backoff_.recordSuccess(clientIP);
}

PinSnapshot PinRotation::buildSnapshotLocked(std::chrono::steady_clock::time_point now) const {
    PinSnapshot s;
    s.windowOpen = windowOpen_;
    s.pinDigits = pinDigits_;
    s.retryAfterSec = backoff_.globalRetryAfterSec(now);
    if (windowOpen_) {
        s.currentPin = current_;
        s.qrSecret = qrSecret_;
        s.secondsRemaining =
            satellite::PairingBackoffTable::ceilSecondsRemaining(windowExpiresAt_, now);
        s.state = PinState::PinActive;
        return s;
    }
    const bool recentlyPaired =
        pairedValid_ && now - pairedAt_ <= std::chrono::seconds(PIN_PAIRED_HOLD_SEC);
    if (recentlyPaired) {
        s.state = PinState::PinPaired;
    } else if (burned_ && s.retryAfterSec > 0) {
        s.state = PinState::PinBurned;
    } else {
        s.state = PinState::PinClosed;
    }
    return s;
}

PinSnapshot PinRotation::openWindow(int digits) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    clearSecretsLocked();
    pinDigits_ = (digits == 6) ? 6 : 4;
    current_ = randomSecretDigits(pinDigits_);
    qrSecret_ = randomSecretHex(QR_SECRET_BYTES);
    windowOpen_ = true;
    burned_ = false;
    windowExpiresAt_ = now + PIN_WINDOW_DURATION;
    return buildSnapshotLocked(now);
}

void PinRotation::closeWindow() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    windowOpen_ = false;
    clearSecretsLocked();
}

bool PinRotation::isWindowOpen() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    expireIfDueLocked(std::chrono::steady_clock::now());
    return windowOpen_;
}

PinVerifyResult PinRotation::verifyPin(std::string_view pin, const std::string& clientIP) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = backoff_.retryAfterSec(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};

    if (constantTimeEqual(pin, current_.view())) {
        recordSuccessLocked(clientIP, now);
        return {PinVerifyStatus::Ok, 0};
    }
    const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
    return {PinVerifyStatus::PinBurned, retryAfter};
}

PinVerifyResult PinRotation::verifyQrSecret(std::string_view qrSecretHex,
                                            const std::string& clientIP) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = backoff_.retryAfterSec(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};

    if (constantTimeEqual(qrSecretHex, qrSecret_.view())) {
        recordSuccessLocked(clientIP, now);
        return {PinVerifyStatus::Ok, 0};
    }
    const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
    return {PinVerifyStatus::PinBurned, retryAfter};
}

PinVerifyResult PinRotation::beginPake(const std::string& suite, const std::string& msg1Hex,
                                       const std::string& deviceId, const std::string& deviceName,
                                       const std::string& channelBinding,
                                       const std::string& clientIP,
                                       Spake2PlusServerResult& outServer) {
    outServer = {};
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = backoff_.retryAfterSec(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};
    if (suite != PAKE_SUITE_V7) {
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }

    outServer = pakeSpake2PlusServerStep(current_.view(), channelBinding, msg1Hex);
    if (!outServer.ok) {
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }
    if (pendingPake_.size() >= MAX_PENDING_PAKE) {
        outServer = {};
        return {PinVerifyStatus::Backoff, 2};
    }

    PendingPakeEntry entry;
    entry.pakeSessionId = randomHex(16);
    entry.deviceId = deviceId;
    entry.deviceName = deviceName;
    entry.clientIP = clientIP;
    entry.channelBinding = channelBinding;
    entry.expectedConfirmClientHex = std::move(outServer.confirmClientHex);
    entry.sharedKeyHex = std::move(outServer.sharedKeyHex);
    entry.expiresAt = now + std::chrono::seconds(PENDING_PAKE_TTL_SEC);
    outServer.pakeSessionId = entry.pakeSessionId;
    // Both confirmClientHex and sharedKeyHex were moved into `entry`; outServer holds neither.
    pendingPake_.push_back(std::move(entry));
    return {PinVerifyStatus::Ok, 0};
}

PinVerifyResult PinRotation::confirmPake(const std::string& suite, const std::string& pakeSessionId,
                                         std::string_view confirmClientHex,
                                         const std::string& deviceId,
                                         const std::string& channelBinding,
                                         const std::string& clientIP,
                                         SecretText& outSharedKeyHex) {
    outSharedKeyHex.clear();
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = backoff_.retryAfterSec(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};

    // Single-use lookup: pop the pending session before evaluating the MAC so
    // an invalid confirm can never probe the same handshake twice.
    auto it =
        std::find_if(pendingPake_.begin(), pendingPake_.end(), [&](const PendingPakeEntry& e) {
            return constantTimeEqual(e.pakeSessionId, pakeSessionId);
        });
    if (it == pendingPake_.end()) {
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }
    PendingPakeEntry entry = std::move(*it);
    pendingPake_.erase(it);

    const bool matched = suite == PAKE_SUITE_V7 && now < entry.expiresAt &&
                         entry.deviceId == deviceId && entry.clientIP == clientIP &&
                         entry.channelBinding == channelBinding &&
                         constantTimeEqual(confirmClientHex, entry.expectedConfirmClientHex.view());
    entry.expectedConfirmClientHex.clear();
    if (!matched) {
        entry.sharedKeyHex.clear();
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }

    outSharedKeyHex = std::move(entry.sharedKeyHex);
    recordSuccessLocked(clientIP, now);
    return {PinVerifyStatus::Ok, 0};
}

bool PinRotation::verify(std::string_view pin) {
    return verifyPin(pin, "").status == PinVerifyStatus::Ok;
}

#ifdef SATELLITE_BUILD_TESTS
void PinRotation::backdateClockForTest(int seconds) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto delta = std::chrono::seconds(seconds);
    windowExpiresAt_ -= delta;
    pairedAt_ -= delta;
    backoff_.backdate(delta);
    for (PendingPakeEntry& pending : pendingPake_) pending.expiresAt -= delta;
}
#endif

PinSnapshot PinRotation::snapshot() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);
    return buildSnapshotLocked(now);
}

std::string buildQrPairingUri(const std::string& hostIp, int port,
                              const std::string& certFingerprintSha256,
                              std::string_view qrSecretHex, const std::string& machineId,
                              const std::string& macAddress) {
    if (qrSecretHex.empty()) return {};
    auto encodeParam = [](std::string_view value) {
        static constexpr char HEX[] = "0123456789ABCDEF";
        std::string out;
        out.reserve(value.size());
        for (unsigned char c : value) {
            const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                    (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                    c == '~' || c == ':';
            if (unreserved) {
                out.push_back(static_cast<char>(c));
            } else {
                const unsigned u = c;
                out.push_back('%');
                out.push_back(HEX[u >> 4U]);
                out.push_back(HEX[u & 0x0FU]);
            }
        }
        return out;
    };
    std::string uri = "dish://pair?v=7";
    if (!machineId.empty()) uri += "&mid=" + encodeParam(machineId);
    uri += "&ip=" + encodeParam(hostIp) + "&port=" + std::to_string(port);
    if (!certFingerprintSha256.empty()) uri += "&fp=" + encodeParam(certFingerprintSha256);
    uri += "&s=" + encodeParam(qrSecretHex);
    if (!macAddress.empty()) uri += "&mac=" + encodeParam(macAddress);
    return uri;
}

bool pakeSpake2PlusClientInit(std::string_view pin, const std::string& channelBinding,
                              std::string& outClientStateHex, std::string& outMsg1Hex) {
    SecretArray<crypto_core_ristretto255_SCALARBYTES> x;
    SecretArray<crypto_core_ristretto255_SCALARBYTES> w;
    uint8_t xB[crypto_core_ristretto255_BYTES];
    uint8_t mPoint[crypto_core_ristretto255_BYTES];
    uint8_t wM[crypto_core_ristretto255_BYTES];
    uint8_t msg1[crypto_core_ristretto255_BYTES];

    crypto_core_ristretto255_scalar_random(x.data());
    derivePasswordScalar(pin, channelBinding, w.data());
    hashToPoint("satellite-spake2plus-v7-M", mPoint);

    const bool ok = crypto_scalarmult_ristretto255_base(xB, x.data()) == 0 &&
                    crypto_scalarmult_ristretto255(wM, w.data(), mPoint) == 0 &&
                    crypto_core_ristretto255_add(msg1, xB, wM) == 0;
    if (ok) {
        SecretArray<crypto_core_ristretto255_SCALARBYTES + crypto_core_ristretto255_BYTES> state;
        std::memcpy(state.data(), x.data(), x.size());
        std::memcpy(state.data() + x.size(), msg1, sizeof(msg1));
        outClientStateHex = hexEncode(state.data(), state.size());
        outMsg1Hex = hexEncode(msg1, sizeof(msg1));
    }
    return ok;
}

Spake2PlusServerResult pakeSpake2PlusServerStep(std::string_view pin,
                                                const std::string& channelBinding,
                                                const std::string& msg1Hex) {
    Spake2PlusServerResult out;
    uint8_t msg1[crypto_core_ristretto255_BYTES];
    if (!hexDecode(msg1Hex, msg1, sizeof(msg1)) ||
        crypto_core_ristretto255_is_valid_point(msg1) != 1) {
        return out;
    }

    SecretArray<crypto_core_ristretto255_SCALARBYTES> y;
    SecretArray<crypto_core_ristretto255_SCALARBYTES> w;
    uint8_t mPoint[crypto_core_ristretto255_BYTES];
    uint8_t nPoint[crypto_core_ristretto255_BYTES];
    uint8_t wM[crypto_core_ristretto255_BYTES];
    uint8_t wN[crypto_core_ristretto255_BYTES];
    uint8_t unblinded[crypto_core_ristretto255_BYTES];
    uint8_t yB[crypto_core_ristretto255_BYTES];
    uint8_t msg2[crypto_core_ristretto255_BYTES];
    SecretArray<crypto_core_ristretto255_BYTES> z;

    crypto_core_ristretto255_scalar_random(y.data());
    derivePasswordScalar(pin, channelBinding, w.data());
    hashToPoint("satellite-spake2plus-v7-M", mPoint);
    hashToPoint("satellite-spake2plus-v7-N", nPoint);

    const bool ok = crypto_scalarmult_ristretto255(wM, w.data(), mPoint) == 0 &&
                    crypto_core_ristretto255_sub(unblinded, msg1, wM) == 0 &&
                    crypto_scalarmult_ristretto255(z.data(), y.data(), unblinded) == 0 &&
                    crypto_scalarmult_ristretto255_base(yB, y.data()) == 0 &&
                    crypto_scalarmult_ristretto255(wN, w.data(), nPoint) == 0 &&
                    crypto_core_ristretto255_add(msg2, yB, wN) == 0;
    if (ok) {
        SecretArray<CRYPTO_KEY_SIZE> sharedKey;
        SecretArray<32> confirmServer;
        SecretArray<32> confirmClient;
        derivePakeKeys(z.data(), msg1, msg2, channelBinding, sharedKey.data(), confirmServer.data(),
                       confirmClient.data());
        out.ok = true;
        out.msg2Hex = hexEncode(msg2, sizeof(msg2));
        out.confirmHex = hexEncode(confirmServer.data(), confirmServer.size());
        out.confirmClientHex =
            satellite::hexEncodeSecret(confirmClient.data(), confirmClient.size());
        out.sharedKeyHex = satellite::hexEncodeSecret(sharedKey.data(), sharedKey.size());
    }
    return out;
}

bool pakeSpake2PlusClientFinish(std::string_view pin, const std::string& channelBinding,
                                const std::string& clientStateHex, const std::string& msg2Hex,
                                const std::string& serverConfirmHex, std::string& outSharedKeyHex,
                                std::string* outClientConfirmHex) {
    SecretArray<crypto_core_ristretto255_SCALARBYTES + crypto_core_ristretto255_BYTES> state;
    uint8_t msg2[crypto_core_ristretto255_BYTES];
    uint8_t expectedConfirm[32];
    if (!hexDecode(clientStateHex, state.data(), state.size()) ||
        !hexDecode(msg2Hex, msg2, sizeof(msg2)) ||
        crypto_core_ristretto255_is_valid_point(msg2) != 1 ||
        !hexDecode(serverConfirmHex, expectedConfirm, sizeof(expectedConfirm))) {
        return false;
    }

    const uint8_t* x = state.data();
    const uint8_t* msg1 = state.data() + crypto_core_ristretto255_SCALARBYTES;
    SecretArray<crypto_core_ristretto255_SCALARBYTES> w;
    uint8_t nPoint[crypto_core_ristretto255_BYTES];
    uint8_t wN[crypto_core_ristretto255_BYTES];
    uint8_t unblinded[crypto_core_ristretto255_BYTES];
    SecretArray<crypto_core_ristretto255_BYTES> z;

    derivePasswordScalar(pin, channelBinding, w.data());
    hashToPoint("satellite-spake2plus-v7-N", nPoint);

    bool ok = false;
    if (crypto_scalarmult_ristretto255(wN, w.data(), nPoint) == 0 &&
        crypto_core_ristretto255_sub(unblinded, msg2, wN) == 0 &&
        crypto_scalarmult_ristretto255(z.data(), x, unblinded) == 0) {
        SecretArray<CRYPTO_KEY_SIZE> sharedKey;
        SecretArray<32> computedServerConfirm;
        SecretArray<32> computedClientConfirm;
        derivePakeKeys(z.data(), msg1, msg2, channelBinding, sharedKey.data(),
                       computedServerConfirm.data(), computedClientConfirm.data());
        if (sodium_memcmp(computedServerConfirm.data(), expectedConfirm,
                          computedServerConfirm.size()) == 0) {
            outSharedKeyHex = hexEncode(sharedKey.data(), sharedKey.size());
            if (outClientConfirmHex != nullptr) {
                *outClientConfirmHex =
                    hexEncode(computedClientConfirm.data(), computedClientConfirm.size());
            }
            ok = true;
        }
    }
    return ok;
}

bool hexDecode(std::string_view hex, uint8_t* out, size_t outLen) {
    if (hex.size() != outLen * 2U) return false;
    if (outLen == 0U) return true;
    size_t binLen = 0U;
    const char* hexEnd = nullptr;
    return sodium_hex2bin(out, outLen, hex.data(), hex.size(), nullptr, &binLen, &hexEnd) == 0 &&
           binLen == outLen && hexEnd == hex.data() + hex.size();
}

bool sodiumInit() {
    return sodium_init() >= 0; // 0 = first init, 1 = already initialized; both OK
}

void generateKeyPair(uint8_t pk[32], uint8_t sk[32]) { crypto_kx_keypair(pk, sk); }

bool computeSharedKey(uint8_t sharedKey[32], const uint8_t clientPk[32], const uint8_t serverSk[32],
                      const uint8_t serverPk[32]) {
    SecretArray<32> rx;
    SecretArray<32> tx;
    const int rc = crypto_kx_server_session_keys(rx.data(), tx.data(), serverPk, serverSk, clientPk);
    if (rc == 0) {
        // Symmetric: both directions key off rx, so the client's tx matches.
        std::memcpy(sharedKey, rx.data(), 32);
    }
    return rc == 0;
}
