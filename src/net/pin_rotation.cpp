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
constexpr std::array<int, 6> BACKOFF_SCHEDULE_SEC = {2, 4, 8, 16, 32, 60};
constexpr size_t MAX_TRACKED_BACKOFF_IPS = 64;
constexpr const char* PAKE_SUITE_V7 = "spake2plus-x25519";

int backoffSecondsForFails(int fails) noexcept {
    if (fails <= 0) return 0;
    const size_t idx =
        std::min<size_t>(static_cast<size_t>(fails - 1), BACKOFF_SCHEDULE_SEC.size() - 1);
    return BACKOFF_SCHEDULE_SEC[idx];
}

int ceilSecondsRemaining(std::chrono::steady_clock::time_point until,
                         std::chrono::steady_clock::time_point now) noexcept {
    if (now >= until) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count();
    return static_cast<int>((ms + 999) / 1000);
}

// Constant-time compare so timing cannot leak how many leading characters matched.
bool constantTimeEqual(const std::string& a, const std::string& b) noexcept {
    return !b.empty() && a.size() == b.size() && sodium_memcmp(a.data(), b.data(), b.size()) == 0;
}

void hashToPoint(const char* label, uint8_t outPoint[crypto_core_ristretto255_BYTES]) {
    uint8_t h[crypto_core_ristretto255_HASHBYTES];
    crypto_generichash(h, sizeof(h), reinterpret_cast<const unsigned char*>(label),
                       std::strlen(label), nullptr, 0);
    crypto_core_ristretto255_from_hash(outPoint, h);
    sodium_memzero(h, sizeof(h));
}

void derivePasswordScalar(const std::string& pin, const std::string& channelBinding,
                          uint8_t outScalar[crypto_core_ristretto255_SCALARBYTES]) {
    crypto_generichash_state st;
    uint8_t h[crypto_core_ristretto255_HASHBYTES];
    crypto_generichash_init(&st, nullptr, 0, sizeof(h));
    static constexpr char DOMAIN_SEP[] = "satellite-spake2plus-v7-w:";
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(DOMAIN_SEP),
                              sizeof(DOMAIN_SEP) - 1);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(pin.data()), pin.size());
    const uint8_t sep = 0x1FU;
    crypto_generichash_update(&st, &sep, 1);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(channelBinding.data()),
                              channelBinding.size());
    crypto_generichash_final(&st, h, sizeof(h));
    crypto_core_ristretto255_scalar_reduce(outScalar, h);
    sodium_memzero(h, sizeof(h));
}

void derivePakeKeys(const uint8_t z[crypto_core_ristretto255_BYTES],
                    const uint8_t msg1[crypto_core_ristretto255_BYTES],
                    const uint8_t msg2[crypto_core_ristretto255_BYTES],
                    const std::string& channelBinding, uint8_t outSharedKey[CRYPTO_KEY_SIZE],
                    uint8_t outServerConfirm[32], uint8_t outClientConfirm[32]) {
    uint8_t transcript[32];
    crypto_generichash_state st;
    crypto_generichash_init(&st, nullptr, 0, sizeof(transcript));
    static constexpr char DOMAIN_T[] = "satellite-spake2plus-v7-transcript:";
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(DOMAIN_T),
                              sizeof(DOMAIN_T) - 1);
    crypto_generichash_update(&st, z, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, msg1, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, msg2, crypto_core_ristretto255_BYTES);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(channelBinding.data()),
                              channelBinding.size());
    crypto_generichash_final(&st, transcript, sizeof(transcript));

    crypto_auth_hmacsha256_state h1;
    crypto_auth_hmacsha256_init(&h1, transcript, sizeof(transcript));
    static constexpr char LABEL_KEY[] = "satellite-pake-v7-key";
    crypto_auth_hmacsha256_update(&h1, reinterpret_cast<const unsigned char*>(LABEL_KEY),
                                  sizeof(LABEL_KEY) - 1);
    crypto_auth_hmacsha256_final(&h1, outSharedKey);

    crypto_auth_hmacsha256_state h2;
    crypto_auth_hmacsha256_init(&h2, outSharedKey, CRYPTO_KEY_SIZE);
    static constexpr char LABEL_CONFIRM[] = "satellite-pake-v7-server-confirm";
    crypto_auth_hmacsha256_update(&h2, reinterpret_cast<const unsigned char*>(LABEL_CONFIRM),
                                  sizeof(LABEL_CONFIRM) - 1);
    crypto_auth_hmacsha256_update(&h2, transcript, sizeof(transcript));
    crypto_auth_hmacsha256_final(&h2, outServerConfirm);

    crypto_auth_hmacsha256_state h3;
    crypto_auth_hmacsha256_init(&h3, outSharedKey, CRYPTO_KEY_SIZE);
    static constexpr char LABEL_CLIENT_CONFIRM[] = "satellite-pake-v7-client-confirm";
    crypto_auth_hmacsha256_update(&h3, reinterpret_cast<const unsigned char*>(LABEL_CLIENT_CONFIRM),
                                  sizeof(LABEL_CLIENT_CONFIRM) - 1);
    crypto_auth_hmacsha256_update(&h3, transcript, sizeof(transcript));
    crypto_auth_hmacsha256_final(&h3, outClientConfirm);

    sodium_memzero(transcript, sizeof(transcript));
}

} // namespace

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

void PinRotation::expireIfDueLocked(std::chrono::steady_clock::time_point now) {
    if (windowOpen_ && now >= windowExpiresAt_) {
        windowOpen_ = false;
        current_.clear();
        qrSecret_.clear();
        pendingPake_.clear();
    }
    prunePendingPakeLocked(now);
}

void PinRotation::prunePendingPakeLocked(std::chrono::steady_clock::time_point now) {
    pendingPake_.erase(
        std::remove_if(pendingPake_.begin(), pendingPake_.end(),
                       [now](const PendingPakeEntry& e) { return now >= e.expiresAt; }),
        pendingPake_.end());
}

int PinRotation::activeBackoffSecLocked(const std::string& clientIP,
                                        std::chrono::steady_clock::time_point now) const {
    int waitSec = ceilSecondsRemaining(globalBackoffUntil_, now);
    if (!clientIP.empty()) {
        const auto it = ipBackoffs_.find(clientIP);
        if (it != ipBackoffs_.end()) {
            waitSec = std::max(waitSec, ceilSecondsRemaining(it->second.until, now));
        }
    }
    return waitSec;
}

int PinRotation::recordFailureAndBurnLocked(const std::string& clientIP,
                                            std::chrono::steady_clock::time_point now) {
    // 1-guess burn: immediately invalidate the active PIN, QR secret, and any
    // pending SPAKE2+ handshake sessions tied to it.
    windowOpen_ = false;
    burned_ = true;
    current_.clear();
    qrSecret_.clear();
    pendingPake_.clear();

    globalFails_++;
    const int globalSec = backoffSecondsForFails(globalFails_);
    const auto globalUntil = now + std::chrono::seconds(globalSec);
    if (globalUntil > globalBackoffUntil_) globalBackoffUntil_ = globalUntil;

    int effectiveSec = globalSec;
    if (!clientIP.empty()) {
        if (ipBackoffs_.size() >= MAX_TRACKED_BACKOFF_IPS && !ipBackoffs_.contains(clientIP)) {
            auto oldest = ipBackoffs_.begin();
            for (auto it = ipBackoffs_.begin(); it != ipBackoffs_.end(); ++it) {
                if (it->second.until < oldest->second.until) oldest = it;
            }
            ipBackoffs_.erase(oldest);
        }
        IpBackoff& entry = ipBackoffs_[clientIP];
        entry.fails++;
        const int ipSec = backoffSecondsForFails(entry.fails);
        entry.until = now + std::chrono::seconds(ipSec);
        effectiveSec = std::max(effectiveSec, ipSec);
    }
    return effectiveSec;
}

void PinRotation::recordSuccessLocked(const std::string& clientIP,
                                      std::chrono::steady_clock::time_point now) {
    windowOpen_ = false;
    burned_ = false;
    current_.clear();
    qrSecret_.clear();
    pendingPake_.clear();
    pairedAt_ = now;
    pairedValid_ = true;
    globalFails_ = 0;
    globalBackoffUntil_ = {};
    if (!clientIP.empty()) ipBackoffs_.erase(clientIP);
}

PinSnapshot PinRotation::buildSnapshotLocked(std::chrono::steady_clock::time_point now) const {
    PinSnapshot s;
    s.windowOpen = windowOpen_;
    s.pinDigits = pinDigits_;
    s.retryAfterSec = ceilSecondsRemaining(globalBackoffUntil_, now);
    if (windowOpen_) {
        s.currentPin = current_;
        s.qrSecret = qrSecret_;
        s.secondsRemaining = ceilSecondsRemaining(windowExpiresAt_, now);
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
    pinDigits_ = (digits == 6) ? 6 : 4;
    current_ = randomDigits(pinDigits_);
    qrSecret_ = randomHex(QR_SECRET_BYTES);
    pendingPake_.clear();
    windowOpen_ = true;
    burned_ = false;
    windowExpiresAt_ = now + PIN_WINDOW_DURATION;
    return buildSnapshotLocked(now);
}

void PinRotation::closeWindow() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    windowOpen_ = false;
    current_.clear();
    qrSecret_.clear();
    pendingPake_.clear();
}

bool PinRotation::isWindowOpen() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    expireIfDueLocked(std::chrono::steady_clock::now());
    return windowOpen_;
}

PinVerifyResult PinRotation::verifyPin(const std::string& pin, const std::string& clientIP) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = activeBackoffSecLocked(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};

    if (constantTimeEqual(pin, current_)) {
        recordSuccessLocked(clientIP, now);
        return {PinVerifyStatus::Ok, 0};
    }
    const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
    return {PinVerifyStatus::PinBurned, retryAfter};
}

PinVerifyResult PinRotation::verifyQrSecret(const std::string& qrSecretHex,
                                            const std::string& clientIP) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = activeBackoffSecLocked(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};

    if (constantTimeEqual(qrSecretHex, qrSecret_)) {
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

    const int waitSec = activeBackoffSecLocked(clientIP, now);
    if (waitSec > 0) return {PinVerifyStatus::Backoff, waitSec};
    if (!windowOpen_) return {PinVerifyStatus::WindowClosed, 0};
    if (suite != PAKE_SUITE_V7) {
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }

    outServer = pakeSpake2PlusServerStep(current_, channelBinding, msg1Hex);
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
    entry.expectedConfirmClientHex = outServer.confirmClientHex;
    entry.sharedKeyHex = outServer.sharedKeyHex;
    entry.expiresAt = now + std::chrono::seconds(PENDING_PAKE_TTL_SEC);
    outServer.pakeSessionId = entry.pakeSessionId;
    // Do NOT hand the unconfirmed key out before Step 2 completes; callers
    // receive it only from confirmPake() after the client proves PIN knowledge.
    outServer.sharedKeyHex.clear();
    pendingPake_.push_back(std::move(entry));
    return {PinVerifyStatus::Ok, 0};
}

PinVerifyResult PinRotation::confirmPake(const std::string& suite, const std::string& pakeSessionId,
                                         const std::string& confirmClientHex,
                                         const std::string& deviceId,
                                         const std::string& channelBinding,
                                         const std::string& clientIP,
                                         std::string& outSharedKeyHex) {
    outSharedKeyHex.clear();
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    expireIfDueLocked(now);

    const int waitSec = activeBackoffSecLocked(clientIP, now);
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
                         constantTimeEqual(confirmClientHex, entry.expectedConfirmClientHex);
    if (!matched) {
        const int retryAfter = recordFailureAndBurnLocked(clientIP, now);
        return {PinVerifyStatus::PinBurned, retryAfter};
    }

    outSharedKeyHex = std::move(entry.sharedKeyHex);
    recordSuccessLocked(clientIP, now);
    return {PinVerifyStatus::Ok, 0};
}

bool PinRotation::verify(const std::string& pin) {
    return verifyPin(pin, "").status == PinVerifyStatus::Ok;
}

#ifdef SATELLITE_BUILD_TESTS
void PinRotation::backdateClockForTest(int seconds) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto delta = std::chrono::seconds(seconds);
    windowExpiresAt_ -= delta;
    pairedAt_ -= delta;
    globalBackoffUntil_ -= delta;
    for (auto& [ip, entry] : ipBackoffs_) {
        (void)ip;
        entry.until -= delta;
    }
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
                              const std::string& qrSecretHex, const std::string& machineId,
                              const std::string& macAddress) {
    if (qrSecretHex.empty()) return {};
    std::string uri = "dish://pair?v=7";
    if (!machineId.empty()) uri += "&mid=" + machineId;
    uri += "&ip=" + hostIp + "&port=" + std::to_string(port);
    if (!certFingerprintSha256.empty()) uri += "&fp=" + certFingerprintSha256;
    uri += "&s=" + qrSecretHex;
    if (!macAddress.empty()) uri += "&mac=" + macAddress;
    return uri;
}

bool pakeSpake2PlusClientInit(const std::string& pin, const std::string& channelBinding,
                              std::string& outClientStateHex, std::string& outMsg1Hex) {
    uint8_t x[crypto_core_ristretto255_SCALARBYTES];
    uint8_t w[crypto_core_ristretto255_SCALARBYTES];
    uint8_t xB[crypto_core_ristretto255_BYTES];
    uint8_t mPoint[crypto_core_ristretto255_BYTES];
    uint8_t wM[crypto_core_ristretto255_BYTES];
    uint8_t msg1[crypto_core_ristretto255_BYTES];

    crypto_core_ristretto255_scalar_random(x);
    derivePasswordScalar(pin, channelBinding, w);
    hashToPoint("satellite-spake2plus-v7-M", mPoint);

    const bool ok = crypto_scalarmult_ristretto255_base(xB, x) == 0 &&
                    crypto_scalarmult_ristretto255(wM, w, mPoint) == 0 &&
                    crypto_core_ristretto255_add(msg1, xB, wM) == 0;
    if (ok) {
        uint8_t state[crypto_core_ristretto255_SCALARBYTES + crypto_core_ristretto255_BYTES];
        std::memcpy(state, x, sizeof(x));
        std::memcpy(state + sizeof(x), msg1, sizeof(msg1));
        outClientStateHex = hexEncode(state, sizeof(state));
        outMsg1Hex = hexEncode(msg1, sizeof(msg1));
        sodium_memzero(state, sizeof(state));
    }
    sodium_memzero(x, sizeof(x));
    sodium_memzero(w, sizeof(w));
    return ok;
}

Spake2PlusServerResult pakeSpake2PlusServerStep(const std::string& pin,
                                                const std::string& channelBinding,
                                                const std::string& msg1Hex) {
    Spake2PlusServerResult out;
    uint8_t msg1[crypto_core_ristretto255_BYTES];
    if (!hexDecode(msg1Hex, msg1, sizeof(msg1)) ||
        crypto_core_ristretto255_is_valid_point(msg1) != 1) {
        return out;
    }

    uint8_t y[crypto_core_ristretto255_SCALARBYTES];
    uint8_t w[crypto_core_ristretto255_SCALARBYTES];
    uint8_t mPoint[crypto_core_ristretto255_BYTES];
    uint8_t nPoint[crypto_core_ristretto255_BYTES];
    uint8_t wM[crypto_core_ristretto255_BYTES];
    uint8_t wN[crypto_core_ristretto255_BYTES];
    uint8_t unblinded[crypto_core_ristretto255_BYTES];
    uint8_t yB[crypto_core_ristretto255_BYTES];
    uint8_t msg2[crypto_core_ristretto255_BYTES];
    uint8_t z[crypto_core_ristretto255_BYTES];

    crypto_core_ristretto255_scalar_random(y);
    derivePasswordScalar(pin, channelBinding, w);
    hashToPoint("satellite-spake2plus-v7-M", mPoint);
    hashToPoint("satellite-spake2plus-v7-N", nPoint);

    const bool ok = crypto_scalarmult_ristretto255(wM, w, mPoint) == 0 &&
                    crypto_core_ristretto255_sub(unblinded, msg1, wM) == 0 &&
                    crypto_scalarmult_ristretto255(z, y, unblinded) == 0 &&
                    crypto_scalarmult_ristretto255_base(yB, y) == 0 &&
                    crypto_scalarmult_ristretto255(wN, w, nPoint) == 0 &&
                    crypto_core_ristretto255_add(msg2, yB, wN) == 0;
    if (ok) {
        uint8_t sharedKey[CRYPTO_KEY_SIZE];
        uint8_t confirmServer[32];
        uint8_t confirmClient[32];
        derivePakeKeys(z, msg1, msg2, channelBinding, sharedKey, confirmServer, confirmClient);
        out.ok = true;
        out.msg2Hex = hexEncode(msg2, sizeof(msg2));
        out.confirmHex = hexEncode(confirmServer, sizeof(confirmServer));
        out.confirmClientHex = hexEncode(confirmClient, sizeof(confirmClient));
        out.sharedKeyHex = hexEncode(sharedKey, sizeof(sharedKey));
        sodium_memzero(sharedKey, sizeof(sharedKey));
        sodium_memzero(confirmServer, sizeof(confirmServer));
        sodium_memzero(confirmClient, sizeof(confirmClient));
    }
    sodium_memzero(y, sizeof(y));
    sodium_memzero(w, sizeof(w));
    sodium_memzero(z, sizeof(z));
    return out;
}

bool pakeSpake2PlusClientFinish(const std::string& pin, const std::string& channelBinding,
                                const std::string& clientStateHex, const std::string& msg2Hex,
                                const std::string& serverConfirmHex, std::string& outSharedKeyHex,
                                std::string* outClientConfirmHex) {
    uint8_t state[crypto_core_ristretto255_SCALARBYTES + crypto_core_ristretto255_BYTES];
    uint8_t msg2[crypto_core_ristretto255_BYTES];
    uint8_t expectedConfirm[32];
    if (!hexDecode(clientStateHex, state, sizeof(state)) ||
        !hexDecode(msg2Hex, msg2, sizeof(msg2)) ||
        crypto_core_ristretto255_is_valid_point(msg2) != 1 ||
        !hexDecode(serverConfirmHex, expectedConfirm, sizeof(expectedConfirm))) {
        sodium_memzero(state, sizeof(state));
        return false;
    }

    const uint8_t* x = state;
    const uint8_t* msg1 = state + crypto_core_ristretto255_SCALARBYTES;
    uint8_t w[crypto_core_ristretto255_SCALARBYTES];
    uint8_t nPoint[crypto_core_ristretto255_BYTES];
    uint8_t wN[crypto_core_ristretto255_BYTES];
    uint8_t unblinded[crypto_core_ristretto255_BYTES];
    uint8_t z[crypto_core_ristretto255_BYTES];

    derivePasswordScalar(pin, channelBinding, w);
    hashToPoint("satellite-spake2plus-v7-N", nPoint);

    bool ok = false;
    if (crypto_scalarmult_ristretto255(wN, w, nPoint) == 0 &&
        crypto_core_ristretto255_sub(unblinded, msg2, wN) == 0 &&
        crypto_scalarmult_ristretto255(z, x, unblinded) == 0) {
        uint8_t sharedKey[CRYPTO_KEY_SIZE];
        uint8_t computedServerConfirm[32];
        uint8_t computedClientConfirm[32];
        derivePakeKeys(z, msg1, msg2, channelBinding, sharedKey, computedServerConfirm,
                       computedClientConfirm);
        if (sodium_memcmp(computedServerConfirm, expectedConfirm, sizeof(computedServerConfirm)) ==
            0) {
            outSharedKeyHex = hexEncode(sharedKey, sizeof(sharedKey));
            if (outClientConfirmHex != nullptr) {
                *outClientConfirmHex =
                    hexEncode(computedClientConfirm, sizeof(computedClientConfirm));
            }
            ok = true;
        }
        sodium_memzero(sharedKey, sizeof(sharedKey));
        sodium_memzero(computedServerConfirm, sizeof(computedServerConfirm));
        sodium_memzero(computedClientConfirm, sizeof(computedClientConfirm));
    }
    sodium_memzero(state, sizeof(state));
    sodium_memzero(w, sizeof(w));
    sodium_memzero(z, sizeof(z));
    return ok;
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
