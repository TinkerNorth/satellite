// SPDX-License-Identifier: LGPL-3.0-or-later

// Clean-room 5-phase Moonlight / Sunshine pairing state machine + Apollo OTP
// pairing + 1-guess burn & exponential backoff lockout hardening.
#pragma once

#include "core/pairing_backoff.h"
#include "core/secret.h"
#include "core/tracked_mutex.h"
#include "gamestream/gs_trust_store.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace satellite::gamestream {

enum class PairStatus : uint8_t {
    Ok,
    WindowClosed,
    LockedOut,
    PinBurned,
    InvalidRequest,
    CryptoFailed,
};

struct PairReply {
    PairStatus status = PairStatus::InvalidRequest;
    bool paired = false;
    uint32_t retryAfterSec = 0;
    std::string fieldName;  // e.g. "plaincert", "challengeresponse", "pairingsecret"
    std::string fieldValue; // uppercase hex payload
    std::string clientUuid; // populated when pairing finishes
    uint32_t permissions = 0;
};

class GameStreamPairing {
  public:
    using ClockFn = std::function<std::chrono::steady_clock::time_point()>;

    explicit GameStreamPairing(GameStreamTrustStore& trustStore, ClockFn clockFn = {});
    ~GameStreamPairing() = default;

    // Opens a time-bounded operator PIN window (never always-live).
    bool openPinWindow(std::string pin, uint32_t ttlSec = 120);

    // Opens a time-bounded Apollo OTP pairing window (PIN + passphrase).
    bool openOtpWindow(std::string otpPin, std::string passphrase, uint32_t ttlSec = 120);

    void closePairingWindows();
    // Purges any in-flight pairing state (phases 1..4) for `uniqueId`,
    // auto-wiping its SecretArray fields. Returns number of entries removed.
    size_t forgetClient(std::string_view uniqueId);
    bool isPinWindowOpen() const;
    bool isOtpWindowOpen() const;

    size_t trackedBackoffIpCount() const;

    // Phase 1 (HTTP): phrase=getservercert&salt=<16B hex>&clientcert=<hex PEM>
    PairReply handleGetServerCert(std::string_view clientIp, std::string_view uniqueId,
                                  std::string_view clientName, std::string_view saltHex,
                                  std::string_view clientCertHex);

    // Phase 2 (HTTP): clientchallenge=<16B AES-ECB hex>
    PairReply handleClientChallenge(std::string_view clientIp, std::string_view uniqueId,
                                    std::string_view challengeHex);

    // Phase 3 (HTTP): serverchallengeresp=<32B AES-ECB hex>
    PairReply handleServerChallengeResp(std::string_view clientIp, std::string_view uniqueId,
                                        std::string_view respHex);

    // Phase 4 (HTTP): clientpairingsecret=<16B secret + RSA-SHA256 sig hex>
    PairReply handleClientPairingSecret(std::string_view clientIp, std::string_view uniqueId,
                                        std::string_view secretHex);

    // Phase 5 (HTTPS mTLS): phrase=pairchallenge with peer TLS certificate.
    // Promotes the Phase-4-verified client into the isolated trust store.
    PairReply handlePairChallengeMtls(std::string_view peerCertFingerprintHex,
                                      std::string_view uniqueId);

    // Apollo OTP pairing: proves knowledge of SHA-256(otpPin || passphrase || salt)
    // and RSA signature over salt with client cert; subject to 1-guess burn + backoff.
    PairReply handleApolloOtpPair(std::string_view clientIp, std::string_view uniqueId,
                                  std::string_view clientName, std::string_view saltHex,
                                  std::string_view clientCertHex, std::string_view otpProofHex,
                                  std::string_view clientSigHex);

    // Derives the standard Moonlight/Sunshine AES-128-ECB pairing key:
    // SHA-256(salt || pin)[0..16].
    static SecretArray<16> derivePairingKey(const std::array<uint8_t, 16>& salt,
                                            std::string_view pin);

    // Derives Apollo OTP proof: SHA-256(otpPin || passphrase || salt).
    static SecretArray<32> deriveApolloOtpProof(std::string_view otpPin,
                                                std::string_view passphrase,
                                                std::span<const uint8_t> salt);

  private:
    struct PendingSession {
        std::string uniqueId;
        std::string clientIp;
        std::string clientName;
        std::string clientCertPem;
        std::string clientCertFingerprint;
        std::vector<uint8_t> clientCertSig;
        std::array<uint8_t, 16> salt{};
        SecretArray<16> aesKey{};
        SecretArray<16> serverSecret{};
        SecretArray<16> serverChallenge{};
        SecretArray<32> clientExpectedHash{};
        int phase = 0; // 1..4
        std::chrono::steady_clock::time_point expiresAt{};

        void clearSecrets() noexcept {
            aesKey.wipe();
            serverSecret.wipe();
            serverChallenge.wipe();
            clientExpectedHash.wipe();
        }
    };

    std::chrono::steady_clock::time_point now() const;
    void clearWindowsAndPendingLocked() noexcept;
    uint32_t checkBackoffLocked(std::string_view clientIp,
                                std::chrono::steady_clock::time_point t) const;
    uint32_t recordFailureAndBurnLocked(std::string_view clientIp,
                                        std::chrono::steady_clock::time_point t);
    void pruneExpiredLocked(std::chrono::steady_clock::time_point t);

    GameStreamTrustStore& trustStore_;
    ClockFn clockFn_;
    mutable TrackedMutex mutex_{"gamestream.pairing"};

    SecretText activePin_;
    std::chrono::steady_clock::time_point pinExpiresAt_{};

    SecretText activeOtpPin_;
    SecretText activeOtpPassphrase_;
    std::chrono::steady_clock::time_point otpExpiresAt_{};

    std::unordered_map<std::string, PendingSession> pendingByUniqueId_;
    std::unordered_map<std::string, PendingSession> phase4ReadyByFingerprint_;
    PairingBackoffTable backoff_;
};

} // namespace satellite::gamestream
