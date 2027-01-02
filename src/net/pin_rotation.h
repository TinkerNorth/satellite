// SPDX-License-Identifier: LGPL-3.0-or-later

// Platform-independent crypto & pairing helpers:
//   - Explicit operator-opened 120 s pairing window (4- or 6-digit PIN + single-use
//     128-bit QR secret + optional SPAKE2+/CPace key agreement bound to server cert).
//   - Strict 1-guess PIN burn + per-IP & global exponential backoff (2..60 s).
//   - Strict hex decoder, rejection-sampled CSPRNG helpers, X25519 key exchange.
#pragma once

#include "core/hex.h"
#include "core/pairing_backoff.h"
#include "core/secret.h"
#include "core/tracked_mutex.h"
#include "core/types.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// PINs and identity tokens are security-sensitive, so these draw from
// libsodium's CSPRNG, never std::mt19937 (deterministic, reconstructable).
// randomDigits is rejection-sampled (randombytes_uniform): no modulo bias.
std::string randomHex(int bytes);
std::string randomDigits(int n);
satellite::SecretText randomSecretHex(int bytes);
satellite::SecretText randomSecretDigits(int n);

// Explicit pairing window snapshot served by GET /api/pin/status and
// POST /api/pair/window on the loopback admin surface.
struct PinSnapshot {
    PinState state = PinState::PinClosed;
    bool windowOpen = false;
    satellite::SecretText currentPin;
    satellite::SecretText previousPin;
    int pinDigits = 4;
    satellite::SecretText qrSecret;
    int secondsRemaining = 0;
    int retryAfterSec = 0;
};

enum class PinVerifyStatus : uint8_t {
    Ok,
    WindowClosed,
    PinBurned,
    Backoff,
};

struct PinVerifyResult {
    PinVerifyStatus status = PinVerifyStatus::WindowClosed;
    int retryAfterSec = 0;
};

struct Spake2PlusServerResult {
    bool ok = false;
    std::string pakeSessionId;
    std::string msg2Hex;
    std::string confirmHex;                 // server confirmation MAC
    satellite::SecretText confirmClientHex; // expected client confirmation MAC
    satellite::SecretText sharedKeyHex;
};

// Operator-gated pairing window with 1-guess PIN burn and per-IP/global
// exponential backoff (2, 4, 8, 16, 32, 60 s). Verification is constant-time.
// The composition root owns the one instance and hands it to both HTTP surfaces.
class PinRotation {
  public:
    static constexpr int WINDOW_DURATION_SEC = 120;
    static constexpr int QR_SECRET_BYTES = 16;
    static constexpr size_t MAX_PENDING_PAKE = 8;
    static constexpr int PENDING_PAKE_TTL_SEC = 30;

    ~PinRotation() = default;

    // Explicitly opens (or refreshes) a 120 s pairing window with a fresh 4- or
    // 6-digit PIN and a single-use 128-bit QR secret.
    PinSnapshot openWindow(int digits = 4);
    void closeWindow();
    bool isWindowOpen();

    // Detailed PIN verification with 1-guess burn and exponential backoff.
    PinVerifyResult verifyPin(std::string_view pin, const std::string& clientIP = "");
    // Single-use 128-bit QR secret verification (constant-time, burns on mismatch).
    PinVerifyResult verifyQrSecret(std::string_view qrSecretHex, const std::string& clientIP = "");
    // Strict 2-step SPAKE2+ (`spake2plus-x25519`) server handshake bound to
    // `channelBinding` (server TLS cert SHA-256 fingerprint).
    // Step 1: derives server msg2 + confirmServer and stages expected client
    // confirm in PendingPakeTable WITHOUT closing the window or pairing.
    PinVerifyResult beginPake(const std::string& suite, const std::string& msg1Hex,
                              const std::string& deviceId, const std::string& deviceName,
                              const std::string& channelBinding, const std::string& clientIP,
                              Spake2PlusServerResult& outServer);
    // Step 2: atomically consumes `pakeSessionId`, verifies `confirmClientHex`
    // in constant time, and either completes pairing (returns derived key) or
    // burns the PIN with exponential backoff (SAT-P0-3).
    PinVerifyResult confirmPake(const std::string& suite, const std::string& pakeSessionId,
                                std::string_view confirmClientHex, const std::string& deviceId,
                                const std::string& channelBinding, const std::string& clientIP,
                                satellite::SecretText& outSharedKeyHex);

    // Purges any staged SPAKE2+ handshake entries belonging to `deviceId`
    // (auto-wiping their SecretText fields on removal). Returns count removed.
    size_t forgetDevice(std::string_view deviceId);

    // Convenience boolean wrapper around verifyPin(pin, "").
    bool verify(std::string_view pin);
    PinSnapshot snapshot();

#ifdef SATELLITE_BUILD_TESTS
    // Test seam: shift the window, paired-flash, and backoff clocks backwards
    // so expiry/backoff paths are testable without real sleeps.
    void backdateClockForTest(int seconds);
#endif

  private:
    struct PendingPakeEntry {
        std::string pakeSessionId;
        std::string deviceId;
        std::string deviceName;
        std::string clientIP;
        std::string channelBinding;
        satellite::SecretText expectedConfirmClientHex;
        satellite::SecretText sharedKeyHex;
        std::chrono::steady_clock::time_point expiresAt{};
    };

    void clearSecretsLocked() noexcept;
    void expireIfDueLocked(std::chrono::steady_clock::time_point now);
    void prunePendingPakeLocked(std::chrono::steady_clock::time_point now);
    int recordFailureAndBurnLocked(const std::string& clientIP,
                                   std::chrono::steady_clock::time_point now);
    void recordSuccessLocked(const std::string& clientIP,
                             std::chrono::steady_clock::time_point now);
    PinSnapshot buildSnapshotLocked(std::chrono::steady_clock::time_point now) const;

    TrackedMutex mtx_{"pairing.pin"};
    // Guarded by mtx_.
    bool windowOpen_ = false;
    bool burned_ = false;
    int pinDigits_ = 4;
    satellite::SecretText current_;
    satellite::SecretText qrSecret_;
    std::chrono::steady_clock::time_point windowExpiresAt_{};
    std::chrono::steady_clock::time_point pairedAt_{};
    bool pairedValid_ = false;
    satellite::PairingBackoffTable backoff_;
    std::vector<PendingPakeEntry> pendingPake_;
};

// Builds `dish://pair?v=7&mid=...&ip=...&port=...&fp=...&s=...(&mac=...)`.
std::string buildQrPairingUri(const std::string& hostIp, int port,
                              const std::string& certFingerprintSha256,
                              std::string_view qrSecretHex, const std::string& machineId,
                              const std::string& macAddress);

// SPAKE2+ (`spake2plus-x25519`) over Ristretto255 + BLAKE2b + HMAC-SHA256.
bool pakeSpake2PlusClientInit(std::string_view pin, const std::string& channelBinding,
                              std::string& outClientStateHex, std::string& outMsg1Hex);
Spake2PlusServerResult pakeSpake2PlusServerStep(std::string_view pin,
                                                const std::string& channelBinding,
                                                const std::string& msg1Hex);
bool pakeSpake2PlusClientFinish(std::string_view pin, const std::string& channelBinding,
                                const std::string& clientStateHex, const std::string& msg2Hex,
                                const std::string& serverConfirmHex, std::string& outSharedKeyHex,
                                std::string* outClientConfirmHex = nullptr);

// Strict: exact length, hex digits only (no sscanf leniency).
bool hexDecode(std::string_view hex, uint8_t* out, size_t outLen);

bool sodiumInit();
void generateKeyPair(uint8_t pk[32], uint8_t sk[32]);
bool computeSharedKey(uint8_t sharedKey[32], const uint8_t clientPk[32], const uint8_t serverSk[32],
                      const uint8_t serverPk[32]);
// Packet AEAD lives in net/session_crypto.h (shared across platforms).
