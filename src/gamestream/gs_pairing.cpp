// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_pairing.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstring>
#include <mutex>

namespace satellite::gamestream {
namespace {

constexpr uint32_t MAX_BACKOFF_SEC = 60U;
constexpr uint32_t PENDING_SESSION_TTL_SEC = 120U;

uint32_t backoffDurationSec(uint32_t failures) noexcept {
    if (failures == 0U) { return 0U; }
    const uint32_t shift = std::min<uint32_t>(failures, 6U);
    const uint32_t sec = 1U << shift; // 2, 4, 8, 16, 32, 64 -> clamped to 60
    return std::min<uint32_t>(sec, MAX_BACKOFF_SEC);
}

bool randomBytes(std::span<uint8_t> out) {
    return RAND_bytes(out.data(), static_cast<int>(out.size())) == 1;
}

bool constantTimeEqual(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
    if (a.size() != b.size()) { return false; }
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

} // namespace

GameStreamPairing::GameStreamPairing(GameStreamTrustStore& trustStore, ClockFn clockFn)
    : trustStore_(trustStore),
      clockFn_(clockFn ? std::move(clockFn) : [] { return std::chrono::steady_clock::now(); }) {}

std::chrono::steady_clock::time_point GameStreamPairing::now() const { return clockFn_(); }

std::array<uint8_t, 16> GameStreamPairing::derivePairingKey(const std::array<uint8_t, 16>& salt,
                                                            std::string_view pin) {
    std::vector<uint8_t> material;
    material.reserve(salt.size() + pin.size());
    material.insert(material.end(), salt.begin(), salt.end());
    material.insert(material.end(), pin.begin(), pin.end());
    const auto digest = sha256Bytes(material);
    std::array<uint8_t, 16> key{};
    std::memcpy(key.data(), digest.data(), key.size());
    return key;
}

std::array<uint8_t, 32> GameStreamPairing::deriveApolloOtpProof(std::string_view otpPin,
                                                                std::string_view passphrase,
                                                                std::span<const uint8_t> salt) {
    std::vector<uint8_t> material;
    material.reserve(otpPin.size() + passphrase.size() + salt.size());
    material.insert(material.end(), otpPin.begin(), otpPin.end());
    material.insert(material.end(), passphrase.begin(), passphrase.end());
    material.insert(material.end(), salt.begin(), salt.end());
    return sha256Bytes(material);
}

bool GameStreamPairing::openPinWindow(std::string pin, uint32_t ttlSec) {
    if (pin.size() < 4U || pin.size() > 16U || ttlSec == 0U) { return false; }
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);
    activePin_ = std::move(pin);
    pinExpiresAt_ = t + std::chrono::seconds(ttlSec);
    pendingByUniqueId_.clear();
    return true;
}

bool GameStreamPairing::openOtpWindow(std::string otpPin, std::string passphrase, uint32_t ttlSec) {
    if (otpPin.size() < 4U || passphrase.size() < 4U || ttlSec == 0U) { return false; }
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);
    activeOtpPin_ = std::move(otpPin);
    activeOtpPassphrase_ = std::move(passphrase);
    otpExpiresAt_ = t + std::chrono::seconds(ttlSec);
    return true;
}

void GameStreamPairing::closePairingWindows() {
    std::lock_guard<TrackedMutex> lock(mutex_);
    activePin_.clear();
    activeOtpPin_.clear();
    activeOtpPassphrase_.clear();
    pendingByUniqueId_.clear();
    phase4ReadyByFingerprint_.clear();
}

bool GameStreamPairing::isPinWindowOpen() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return !activePin_.empty() && now() < pinExpiresAt_;
}

bool GameStreamPairing::isOtpWindowOpen() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return !activeOtpPin_.empty() && !activeOtpPassphrase_.empty() && now() < otpExpiresAt_;
}

uint32_t GameStreamPairing::checkBackoffLocked(std::string_view clientIp,
                                               std::chrono::steady_clock::time_point t) const {
    uint32_t waitSec = 0;
    const auto checkOne = [&](const BackoffState& state) {
        if (t < state.lockedUntil) {
            const auto rem =
                std::chrono::duration_cast<std::chrono::seconds>(state.lockedUntil - t).count();
            waitSec = std::max<uint32_t>(waitSec, static_cast<uint32_t>(rem > 0 ? rem : 1));
        }
    };
    checkOne(globalBackoff_);
    const auto it = backoffByIp_.find(std::string(clientIp));
    if (it != backoffByIp_.end()) { checkOne(it->second); }
    return waitSec;
}

uint32_t GameStreamPairing::retryAfterSeconds(std::string_view clientIp) const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return checkBackoffLocked(clientIp, now());
}

uint32_t GameStreamPairing::recordFailureAndBurnLocked(std::string_view clientIp,
                                                       std::chrono::steady_clock::time_point t) {
    // 1-guess burn: immediately invalidate both active pairing windows and any
    // in-flight unauthenticated pairing sessions.
    activePin_.clear();
    activeOtpPin_.clear();
    activeOtpPassphrase_.clear();
    pendingByUniqueId_.clear();

    auto& ipState = backoffByIp_[std::string(clientIp)];
    ++ipState.failures;
    const uint32_t ipWait = backoffDurationSec(ipState.failures);
    ipState.lockedUntil = t + std::chrono::seconds(ipWait);

    ++globalBackoff_.failures;
    const uint32_t globalWait = backoffDurationSec(globalBackoff_.failures);
    globalBackoff_.lockedUntil = t + std::chrono::seconds(globalWait);

    return std::max(ipWait, globalWait);
}

void GameStreamPairing::pruneExpiredLocked(std::chrono::steady_clock::time_point t) {
    if (!activePin_.empty() && t >= pinExpiresAt_) { activePin_.clear(); }
    if (!activeOtpPin_.empty() && t >= otpExpiresAt_) {
        activeOtpPin_.clear();
        activeOtpPassphrase_.clear();
    }
    for (auto it = pendingByUniqueId_.begin(); it != pendingByUniqueId_.end();) {
        if (t >= it->second.expiresAt) {
            it = pendingByUniqueId_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = phase4ReadyByFingerprint_.begin(); it != phase4ReadyByFingerprint_.end();) {
        if (t >= it->second.expiresAt) {
            it = phase4ReadyByFingerprint_.erase(it);
        } else {
            ++it;
        }
    }
}

PairReply GameStreamPairing::handleGetServerCert(std::string_view clientIp,
                                                 std::string_view uniqueId,
                                                 std::string_view clientName,
                                                 std::string_view saltHex,
                                                 std::string_view clientCertHex) {
    PairReply reply;
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    if (const uint32_t wait = checkBackoffLocked(clientIp, t); wait > 0U) {
        reply.status = PairStatus::LockedOut;
        reply.retryAfterSec = wait;
        return reply;
    }
    if (activePin_.empty() || t >= pinExpiresAt_) {
        reply.status = PairStatus::WindowClosed;
        return reply;
    }
    if (uniqueId.empty() || saltHex.size() != 32U || clientCertHex.empty()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    const auto saltBytes = fromHex(saltHex);
    const auto certBytes = fromHex(clientCertHex);
    if (!saltBytes || saltBytes->size() != 16U || !certBytes || certBytes->empty()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    std::string clientCertPem(reinterpret_cast<const char*>(certBytes->data()), certBytes->size());
    if (!isValidX509Pem(clientCertPem)) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }
    const auto clientFp = certFingerprintSha256Hex(clientCertPem);
    const auto clientSig = certSignatureBytes(clientCertPem);
    if (!clientFp || !clientSig) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    const auto serverId = trustStore_.serverIdentity();
    if (serverId.certPem.empty() || serverId.keyPem.empty()) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    PendingSession session;
    session.uniqueId = std::string(uniqueId);
    session.clientIp = std::string(clientIp);
    session.clientName = clientName.empty() ? "Moonlight Client" : std::string(clientName);
    session.clientCertPem = std::move(clientCertPem);
    session.clientCertFingerprint = *clientFp;
    session.clientCertSig = *clientSig;
    std::memcpy(session.salt.data(), saltBytes->data(), 16U);
    session.aesKey = derivePairingKey(session.salt, activePin_);
    if (!randomBytes(session.serverSecret) || !randomBytes(session.serverChallenge)) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }
    session.phase = 1;
    session.expiresAt = t + std::chrono::seconds(PENDING_SESSION_TTL_SEC);
    pendingByUniqueId_[session.uniqueId] = std::move(session);

    reply.status = PairStatus::Ok;
    reply.paired = true;
    reply.fieldName = "plaincert";
    reply.fieldValue = toHexUpper(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(serverId.certPem.data()), serverId.certPem.size()));
    return reply;
}

PairReply GameStreamPairing::handleClientChallenge(std::string_view clientIp,
                                                   std::string_view uniqueId,
                                                   std::string_view challengeHex) {
    PairReply reply;
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    if (const uint32_t wait = checkBackoffLocked(clientIp, t); wait > 0U) {
        reply.status = PairStatus::LockedOut;
        reply.retryAfterSec = wait;
        return reply;
    }
    const auto it = pendingByUniqueId_.find(std::string(uniqueId));
    if (it == pendingByUniqueId_.end() || it->second.phase != 1) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }
    const auto encChallenge = fromHex(challengeHex);
    if (!encChallenge || encChallenge->size() != 16U) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    const auto plainChallenge = aes128EcbDecrypt(it->second.aesKey, *encChallenge);
    if (!plainChallenge || plainChallenge->size() != 16U) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    const auto serverId = trustStore_.serverIdentity();
    const auto serverSig = certSignatureBytes(serverId.certPem);
    if (!serverSig) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    std::vector<uint8_t> hashInput;
    hashInput.reserve(16U + serverSig->size() + 16U);
    hashInput.insert(hashInput.end(), plainChallenge->begin(), plainChallenge->end());
    hashInput.insert(hashInput.end(), serverSig->begin(), serverSig->end());
    hashInput.insert(hashInput.end(), it->second.serverSecret.begin(),
                     it->second.serverSecret.end());
    const auto responseHash = sha256Bytes(hashInput);

    std::array<uint8_t, 48> responsePlain{};
    std::memcpy(responsePlain.data(), responseHash.data(), 32U);
    std::memcpy(responsePlain.data() + 32U, it->second.serverChallenge.data(), 16U);

    const auto encResponse = aes128EcbEncrypt(it->second.aesKey, responsePlain);
    if (!encResponse) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    it->second.phase = 2;
    reply.status = PairStatus::Ok;
    reply.paired = true;
    reply.fieldName = "challengeresponse";
    reply.fieldValue = toHexUpper(*encResponse);
    return reply;
}

PairReply GameStreamPairing::handleServerChallengeResp(std::string_view clientIp,
                                                       std::string_view uniqueId,
                                                       std::string_view respHex) {
    PairReply reply;
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    if (const uint32_t wait = checkBackoffLocked(clientIp, t); wait > 0U) {
        reply.status = PairStatus::LockedOut;
        reply.retryAfterSec = wait;
        return reply;
    }
    const auto it = pendingByUniqueId_.find(std::string(uniqueId));
    if (it == pendingByUniqueId_.end() || it->second.phase != 2) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }
    const auto encResp = fromHex(respHex);
    if (!encResp || encResp->size() != 32U) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    const auto plainHash = aes128EcbDecrypt(it->second.aesKey, *encResp);
    if (!plainHash || plainHash->size() != 32U) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }
    std::memcpy(it->second.clientExpectedHash.data(), plainHash->data(), 32U);

    const auto serverId = trustStore_.serverIdentity();
    const auto sig = signRsaSha256(serverId.keyPem, it->second.serverSecret);
    if (!sig) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    std::vector<uint8_t> secretAndSig;
    secretAndSig.reserve(16U + sig->size());
    secretAndSig.insert(secretAndSig.end(), it->second.serverSecret.begin(),
                        it->second.serverSecret.end());
    secretAndSig.insert(secretAndSig.end(), sig->begin(), sig->end());

    it->second.phase = 3;
    reply.status = PairStatus::Ok;
    reply.paired = true;
    reply.fieldName = "pairingsecret";
    reply.fieldValue = toHexUpper(secretAndSig);
    return reply;
}

PairReply GameStreamPairing::handleClientPairingSecret(std::string_view clientIp,
                                                       std::string_view uniqueId,
                                                       std::string_view secretHex) {
    PairReply reply;
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    if (const uint32_t wait = checkBackoffLocked(clientIp, t); wait > 0U) {
        reply.status = PairStatus::LockedOut;
        reply.retryAfterSec = wait;
        return reply;
    }
    const auto it = pendingByUniqueId_.find(std::string(uniqueId));
    if (it == pendingByUniqueId_.end() || it->second.phase != 3) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }
    const auto payload = fromHex(secretHex);
    if (!payload || payload->size() <= 16U) {
        const uint32_t wait = recordFailureAndBurnLocked(clientIp, t);
        reply.status = PairStatus::PinBurned;
        reply.retryAfterSec = wait;
        return reply;
    }

    const std::span<const uint8_t> clientSecret(payload->data(), 16U);
    const std::span<const uint8_t> clientSig(payload->data() + 16U, payload->size() - 16U);

    // 1) Verify the client's RSA-SHA256 signature over clientSecret.
    if (!verifyRsaSha256(it->second.clientCertPem, clientSecret, clientSig)) {
        const uint32_t wait = recordFailureAndBurnLocked(clientIp, t);
        reply.status = PairStatus::PinBurned;
        reply.retryAfterSec = wait;
        return reply;
    }

    // 2) Verify Phase-3 hash commits to serverChallenge || clientCertSig || clientSecret.
    // A wrong PIN diverges here -> immediate 1-guess burn + backoff!
    std::vector<uint8_t> hashInput;
    hashInput.reserve(16U + it->second.clientCertSig.size() + 16U);
    hashInput.insert(hashInput.end(), it->second.serverChallenge.begin(),
                     it->second.serverChallenge.end());
    hashInput.insert(hashInput.end(), it->second.clientCertSig.begin(),
                     it->second.clientCertSig.end());
    hashInput.insert(hashInput.end(), clientSecret.begin(), clientSecret.end());
    const auto computedHash = sha256Bytes(hashInput);

    if (!constantTimeEqual(computedHash, it->second.clientExpectedHash)) {
        const uint32_t wait = recordFailureAndBurnLocked(clientIp, t);
        reply.status = PairStatus::PinBurned;
        reply.retryAfterSec = wait;
        return reply;
    }

    // Phase 4 verified! Move to pending-mTLS stage and consume the PIN window.
    PendingSession ready = std::move(it->second);
    ready.phase = 4;
    ready.expiresAt = t + std::chrono::seconds(PENDING_SESSION_TTL_SEC);
    const std::string fp = ready.clientCertFingerprint;
    pendingByUniqueId_.erase(it);
    activePin_.clear();
    phase4ReadyByFingerprint_[fp] = std::move(ready);

    // Reset backoff for this IP on successful proof of PIN.
    backoffByIp_.erase(std::string(clientIp));
    globalBackoff_.failures = 0;

    reply.status = PairStatus::Ok;
    reply.paired = true;
    return reply;
}

PairReply GameStreamPairing::handlePairChallengeMtls(std::string_view peerCertFingerprintHex,
                                                     std::string_view uniqueId) {
    PairReply reply;
    if (peerCertFingerprintHex.empty()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    // If already paired and matching mTLS cert fingerprint, report paired=1.
    if (const auto existing = trustStore_.findByFingerprint(peerCertFingerprintHex);
        existing.has_value()) {
        reply.status = PairStatus::Ok;
        reply.paired = true;
        reply.clientUuid = existing->uuid;
        reply.permissions = existing->permissions;
        return reply;
    }

    const auto it = phase4ReadyByFingerprint_.find(std::string(peerCertFingerprintHex));
    if (it == phase4ReadyByFingerprint_.end()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    PendingSession ready = std::move(it->second);
    phase4ReadyByFingerprint_.erase(it);
    const std::string finalUuid = uniqueId.empty() ? ready.uniqueId : std::string(uniqueId);
    const auto stored =
        trustStore_.addOrUpdateClient(finalUuid, ready.clientName, std::move(ready.clientCertPem));
    if (!stored) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    reply.status = PairStatus::Ok;
    reply.paired = true;
    reply.clientUuid = stored->uuid;
    reply.permissions = stored->permissions;
    return reply;
}

PairReply
GameStreamPairing::handleApolloOtpPair(std::string_view clientIp, std::string_view uniqueId,
                                       std::string_view clientName, std::string_view saltHex,
                                       std::string_view clientCertHex, std::string_view otpProofHex,
                                       std::string_view clientSigHex) {
    PairReply reply;
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto t = now();
    pruneExpiredLocked(t);

    if (const uint32_t wait = checkBackoffLocked(clientIp, t); wait > 0U) {
        reply.status = PairStatus::LockedOut;
        reply.retryAfterSec = wait;
        return reply;
    }
    if (activeOtpPin_.empty() || activeOtpPassphrase_.empty() || t >= otpExpiresAt_) {
        reply.status = PairStatus::WindowClosed;
        return reply;
    }
    if (uniqueId.empty() || saltHex.size() != 32U || clientCertHex.empty() ||
        otpProofHex.size() != 64U || clientSigHex.empty()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    const auto saltBytes = fromHex(saltHex);
    const auto certBytes = fromHex(clientCertHex);
    const auto proofBytes = fromHex(otpProofHex);
    const auto sigBytes = fromHex(clientSigHex);
    if (!saltBytes || saltBytes->size() != 16U || !certBytes || certBytes->empty() || !proofBytes ||
        proofBytes->size() != 32U || !sigBytes || sigBytes->empty()) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    std::string clientCertPem(reinterpret_cast<const char*>(certBytes->data()), certBytes->size());
    if (!isValidX509Pem(clientCertPem)) {
        reply.status = PairStatus::InvalidRequest;
        return reply;
    }

    // 1) Verify OTP proof in constant time; burn window on first wrong guess.
    const auto expectedProof =
        deriveApolloOtpProof(activeOtpPin_, activeOtpPassphrase_, *saltBytes);
    if (!constantTimeEqual(expectedProof, *proofBytes)) {
        const uint32_t wait = recordFailureAndBurnLocked(clientIp, t);
        reply.status = PairStatus::PinBurned;
        reply.retryAfterSec = wait;
        return reply;
    }

    // 2) Verify client possesses private key matching the submitted certificate.
    if (!verifyRsaSha256(clientCertPem, *saltBytes, *sigBytes)) {
        const uint32_t wait = recordFailureAndBurnLocked(clientIp, t);
        reply.status = PairStatus::PinBurned;
        reply.retryAfterSec = wait;
        return reply;
    }

    const auto stored = trustStore_.addOrUpdateClient(
        std::string(uniqueId), clientName.empty() ? "Apollo Client" : std::string(clientName),
        std::move(clientCertPem));
    if (!stored) {
        reply.status = PairStatus::CryptoFailed;
        return reply;
    }

    // Single-use OTP: burn immediately after successful pairing.
    activeOtpPin_.clear();
    activeOtpPassphrase_.clear();
    backoffByIp_.erase(std::string(clientIp));
    globalBackoff_.failures = 0;

    const auto serverId = trustStore_.serverIdentity();
    reply.status = PairStatus::Ok;
    reply.paired = true;
    reply.fieldName = "plaincert";
    reply.fieldValue = toHexUpper(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(serverId.certPem.data()), serverId.certPem.size()));
    reply.clientUuid = stored->uuid;
    reply.permissions = stored->permissions;
    return reply;
}

bool GameStreamPairing::isPendingMtlsFingerprint(std::string_view fingerprintHex) const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto it = phase4ReadyByFingerprint_.find(std::string(fingerprintHex));
    return it != phase4ReadyByFingerprint_.end() && now() < it->second.expiresAt;
}

} // namespace satellite::gamestream
