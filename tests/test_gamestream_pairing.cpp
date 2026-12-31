// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_pairing.h"
#include "gamestream/gs_trust_store.h"
#include "given_back_memory.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

using namespace satellite::gamestream;

namespace {

struct FakeClock {
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point operator()() const { return now; }
    void advanceSec(int64_t sec) { now += std::chrono::seconds(sec); }
};

struct TestClientCreds {
    std::string uuid;
    std::string name;
    ServerIdentityPem id;
    std::string fp;
};

TestClientCreds makeClient(std::string uuid, std::string name) {
    auto id = generateSelfSignedRsa2048(name);
    EXPECT(id.has_value());
    if (!id) { return {}; }
    auto fp = certFingerprintSha256Hex(id->certPem);
    EXPECT(fp.has_value());
    if (!fp) { return {}; }
    return TestClientCreds{std::move(uuid), std::move(name), std::move(*id), std::move(*fp)};
}

std::array<uint8_t, 16> clientSalt() {
    std::array<uint8_t, 16> salt{};
    for (size_t i = 0; i < 16U; ++i) { salt[i] = static_cast<uint8_t>(0x10U + i); }
    return salt;
}

// Runs a full 5-phase Moonlight/Sunshine client handshake against `pairing`, or the first three
// phases of one, where Satellite has told its secret and waits for the client's.
PairReply runFivePhaseClient(GameStreamPairing& pairing, const TestClientCreds& client,
                             std::string_view clientIp, std::string_view clientPin,
                             bool corruptClientSig = false,
                             std::array<uint8_t, 16>* onlyUntilServerSecret = nullptr) {
    const std::array<uint8_t, 16> salt = clientSalt();
    std::array<uint8_t, 16> clientChallenge{};
    std::array<uint8_t, 16> clientSecret{};
    for (size_t i = 0; i < 16U; ++i) {
        clientChallenge[i] = static_cast<uint8_t>(0x40U + i);
        clientSecret[i] = static_cast<uint8_t>(0x80U + i);
    }

    const std::string saltHex = toHexUpper(salt);
    const std::string certHex = toHexUpper(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(client.id.certPem.data()), client.id.certPem.size()));

    // Phase 1
    auto r1 = pairing.handleGetServerCert(clientIp, client.uuid, client.name, saltHex, certHex);
    if (r1.status != PairStatus::Ok) { return r1; }
    const auto srvCertBytes = fromHex(r1.fieldValue);
    EXPECT(srvCertBytes.has_value());
    if (!srvCertBytes) { return {}; }
    std::string srvCertPem(reinterpret_cast<const char*>(srvCertBytes->data()),
                           srvCertBytes->size());
    EXPECT(isValidX509Pem(srvCertPem));

    const auto aesKey = GameStreamPairing::derivePairingKey(salt, clientPin);

    // Phase 2
    const auto encChallenge = aes128EcbEncrypt(aesKey, clientChallenge);
    EXPECT(encChallenge.has_value());
    if (!encChallenge) { return {}; }
    auto r2 = pairing.handleClientChallenge(clientIp, client.uuid, toHexUpper(*encChallenge));
    if (r2.status != PairStatus::Ok) { return r2; }

    const auto encRespBytes = fromHex(r2.fieldValue);
    EXPECT(encRespBytes.has_value());
    if (!encRespBytes) { return {}; }
    const auto plainResp = aes128EcbDecrypt(aesKey, *encRespBytes);
    EXPECT(plainResp.has_value() && plainResp->size() == 48U);
    if (!plainResp || plainResp->size() != 48U) { return {}; }

    std::array<uint8_t, 32> srvHash{};
    std::array<uint8_t, 16> srvChallenge{};
    std::memcpy(srvHash.data(), plainResp->data(), 32U);
    std::memcpy(srvChallenge.data(), plainResp->data() + 32U, 16U);

    // Phase 3
    const auto clientCertSig = certSignatureBytes(client.id.certPem);
    EXPECT(clientCertSig.has_value());
    if (!clientCertSig) { return {}; }
    std::vector<uint8_t> clientHashIn;
    clientHashIn.insert(clientHashIn.end(), srvChallenge.begin(), srvChallenge.end());
    clientHashIn.insert(clientHashIn.end(), clientCertSig->begin(), clientCertSig->end());
    clientHashIn.insert(clientHashIn.end(), clientSecret.begin(), clientSecret.end());
    const auto clientHash = sha256Bytes(clientHashIn);
    const auto encClientHash = aes128EcbEncrypt(aesKey, clientHash);
    EXPECT(encClientHash.has_value());
    if (!encClientHash) { return {}; }

    auto r3 = pairing.handleServerChallengeResp(clientIp, client.uuid, toHexUpper(*encClientHash));
    if (r3.status != PairStatus::Ok) { return r3; }

    // Client verifies server pairingsecret when PIN matches.
    const auto srvSecretAndSig = fromHex(r3.fieldValue);
    EXPECT(srvSecretAndSig.has_value() && srvSecretAndSig->size() > 16U);
    if (!srvSecretAndSig || srvSecretAndSig->size() <= 16U) { return {}; }
    if (r3.status == PairStatus::Ok && !corruptClientSig) {
        const std::span<const uint8_t> srvSecret(srvSecretAndSig->data(), 16U);
        const std::span<const uint8_t> srvSig(srvSecretAndSig->data() + 16U,
                                              srvSecretAndSig->size() - 16U);
        EXPECT(verifyRsaSha256(srvCertPem, srvSecret, srvSig));
    }
    if (onlyUntilServerSecret != nullptr) {
        std::memcpy(onlyUntilServerSecret->data(), srvSecretAndSig->data(), 16U);
        return r3;
    }

    // Phase 4
    auto sig = signRsaSha256(client.id.keyPem, clientSecret);
    EXPECT(sig.has_value());
    if (!sig) { return {}; }
    if (corruptClientSig) { (*sig)[0] ^= 0xFFU; }
    std::vector<uint8_t> secretAndSig(clientSecret.begin(), clientSecret.end());
    secretAndSig.insert(secretAndSig.end(), sig->begin(), sig->end());
    auto r4 = pairing.handleClientPairingSecret(clientIp, client.uuid, toHexUpper(secretAndSig));
    if (r4.status != PairStatus::Ok) { return r4; }

    // Phase 5 (mTLS)
    return pairing.handlePairChallengeMtls(client.fp, client.uuid);
}

void testDestructionWipesOpenWindows() {
    TEST("~GameStreamPairing: open windows' secrets are wiped from the memory it leaves");
    GameStreamTrustStore store;
    alignas(GameStreamPairing) std::array<unsigned char, sizeof(GameStreamPairing)> memory{};
    auto* const pairing = new (memory.data()) GameStreamPairing(store);
    EXPECT(pairing->openPinWindow("4821736") && pairing->openOtpWindow("9054127", "correct-horse"));
    // Each without its first character, which the string's own destructor may clear.
    const auto held = [&memory] {
        int found = 0;
        for (const std::string_view secret : {"821736", "054127", "orrect-horse"}) {
            const auto at = std::search(memory.begin(), memory.end(), secret.begin(), secret.end());
            found += at != memory.end() ? 1 : 0;
        }
        return found;
    };
    EXPECT_EQ(held(), 3);
    // Called where the compiler cannot look inside, or it may take the memory for dead.
    void (*volatile const destroy)(GameStreamPairing*) = [](GameStreamPairing* gone) {
        gone->~GameStreamPairing();
    };
    destroy(pairing);
    EXPECT_EQ(held(), 0);
}

using satellite::test::GivenBackMemory;

std::string_view textOf(const std::array<uint8_t, 16>& secret) {
    return {reinterpret_cast<const char*>(secret.data()), secret.size()};
}

void testNoKeyIsLeftBehind() {
    TEST("a pairing that goes through leaves its AES key in no memory that is given back");
    GameStreamTrustStore store;
    EXPECT(store.initialize());
    GameStreamPairing pairing(store);
    const TestClientCreds client = makeClient("uuid-key", "TV");
    EXPECT(pairing.openPinWindow("4821"));
    const auto key = GameStreamPairing::derivePairingKey(clientSalt(), "4821");
    const GivenBackMemory watched(textOf(key));
    EXPECT(runFivePhaseClient(pairing, client, "192.168.1.50", "4821").status == PairStatus::Ok);
    EXPECT_EQ(watched.blocksWithTheSecret(), 0);
}

void testDestructionWipesAPairingThatIsHalfway() {
    const auto key = GameStreamPairing::derivePairingKey(clientSalt(), "4821");
    for (const bool isTheKey : {true, false}) {
        TEST(std::string("~GameStreamPairing: ") +
             (isTheKey ? "the AES key" : "the server's secret") +
             " of a pairing that is halfway is wiped");
        GameStreamTrustStore store;
        EXPECT(store.initialize());
        auto pairing = std::make_unique<GameStreamPairing>(store);
        const TestClientCreds client = makeClient("uuid-half", "TV");
        EXPECT(pairing->openPinWindow("4821"));
        std::array<uint8_t, 16> secret{};
        EXPECT(
            runFivePhaseClient(*pairing, client, "192.168.1.50", "4821", false, &secret).status ==
            PairStatus::Ok);
        const GivenBackMemory watched(textOf(isTheKey ? key : secret));
        pairing.reset();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }
}

void testLockedOutAtEveryStep() {
    TEST("an address that is locked out is turned away at every step");
    GameStreamTrustStore store;
    EXPECT(store.initialize());
    GameStreamPairing pairing(store);
    const TestClientCreds client = makeClient("atk-2", "BruteForcer");
    EXPECT(pairing.openPinWindow("7391"));
    EXPECT(runFivePhaseClient(pairing, client, "10.0.0.99", "0000").status ==
           PairStatus::PinBurned);
    const std::string hex(64, 'a');
    const PairReply replies[] = {
        pairing.handleClientChallenge("10.0.0.99", client.uuid, hex),
        pairing.handleServerChallengeResp("10.0.0.99", client.uuid, hex),
        pairing.handleClientPairingSecret("10.0.0.99", client.uuid, hex),
        pairing.handleApolloOtpPair("10.0.0.99", client.uuid, "", hex, hex, hex, hex),
    };
    for (const PairReply& reply : replies) {
        EXPECT(reply.status == PairStatus::LockedOut);
        EXPECT(reply.retryAfterSec > 0U);
    }
}

void testOtpSignedByAnother() {
    TEST("Apollo OTP: the right words signed with another's key burn the window");
    GameStreamTrustStore store;
    EXPECT(store.initialize());
    GameStreamPairing pairing(store);
    const TestClientCreds shown = makeClient("art-2", "Artemis");
    const TestClientCreds signing = makeClient("art-3", "Another");
    const std::array<uint8_t, 16> salt = clientSalt();
    const auto signature = signRsaSha256(signing.id.keyPem, salt);
    EXPECT(signature.has_value());
    if (!signature) return;
    EXPECT(pairing.openOtpWindow("6543", "correct-horse"));
    const auto proof = GameStreamPairing::deriveApolloOtpProof("6543", "correct-horse", salt);
    const std::string& cert = shown.id.certPem;
    const PairReply reply = pairing.handleApolloOtpPair(
        "192.168.1.88", shown.uuid, shown.name, toHexUpper(salt),
        toHexUpper({reinterpret_cast<const uint8_t*>(cert.data()), cert.size()}), toHexUpper(proof),
        toHexUpper(*signature));
    EXPECT(reply.status == PairStatus::PinBurned);
    EXPECT(!pairing.isOtpWindowOpen());
    EXPECT_EQ(store.clientCount(), size_t{0});
}

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_pairing", [] {
        const auto tmpDir =
            std::filesystem::temp_directory_path() / "satellite_test_gamestream_pairing";
        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);

        {
            TEST("isolated trust store persists gamestream_paired.json and enforces Apollo perms");
            GameStreamTrustStore store(tmpDir);
            EXPECT(store.initialize());
            EXPECT(std::filesystem::exists(store.serverCertPath()));
            EXPECT(std::filesystem::exists(store.serverKeyPath()));
            EXPECT(store.pairedJsonPath().filename() == "gamestream_paired.json");

            const auto c1 = makeClient("uuid-1", "Living Room TV");
            const auto c2 = makeClient("uuid-2", "Guest Tablet");

            const auto added1 = store.addOrUpdateClient(c1.uuid, c1.name, c1.id.certPem);
            EXPECT(added1.has_value());
            EXPECT_EQ(added1->permissions, PERM_ALL);
            EXPECT(added1->isPrimary);

            const auto added2 = store.addOrUpdateClient(c2.uuid, c2.name, c2.id.certPem);
            EXPECT(added2.has_value());
            EXPECT_EQ(added2->permissions, PERM_VIEW_ONLY);
            EXPECT(!added2->isPrimary);

            EXPECT(store.setClientPermissions(c2.uuid, PERM_VIEW_ONLY | PERM_CONTROLLER_INPUT));

            // Reload from disk into a fresh trust store instance.
            GameStreamTrustStore reloaded(tmpDir);
            EXPECT(reloaded.initialize());
            EXPECT_EQ(reloaded.clientCount(), size_t{2});
            const auto r1 = reloaded.findByFingerprint(c1.fp);
            const auto r2 = reloaded.findByUuid(c2.uuid);
            EXPECT(r1.has_value() && r1->permissions == PERM_ALL);
            EXPECT(r2.has_value() && r2->permissions == (PERM_VIEW_ONLY | PERM_CONTROLLER_INPUT));
            EXPECT(reloaded.removeClient(c2.uuid));
            EXPECT_EQ(reloaded.clientCount(), size_t{1});
        }

        {
            TEST("full 5-phase Moonlight pairing succeeds only while window is open");
            FakeClock clock;
            GameStreamTrustStore store;
            EXPECT(store.initialize());
            GameStreamPairing pairing(store, [&] { return clock(); });

            const auto c1 = makeClient("ml-1", "Steam Deck");
            const auto c2 = makeClient("ml-2", "Apple TV");

            // Closed window rejects immediately.
            auto closed = runFivePhaseClient(pairing, c1, "192.168.1.50", "4821");
            EXPECT(closed.status == PairStatus::WindowClosed);
            EXPECT_EQ(store.clientCount(), size_t{0});

            // Open window -> 1st client completes all 5 phases -> PERM_ALL, window burned.
            EXPECT(pairing.openPinWindow("4821", 120));
            EXPECT(pairing.isPinWindowOpen());
            auto ok1 = runFivePhaseClient(pairing, c1, "192.168.1.50", "4821");
            EXPECT(ok1.status == PairStatus::Ok);
            EXPECT(ok1.paired);
            EXPECT_EQ(ok1.permissions, PERM_ALL);
            EXPECT(!pairing.isPinWindowOpen());
            EXPECT_EQ(store.clientCount(), size_t{1});

            // Open window for 2nd client -> completes all 5 phases -> PERM_VIEW_ONLY.
            EXPECT(pairing.openPinWindow("9304", 120));
            auto ok2 = runFivePhaseClient(pairing, c2, "192.168.1.51", "9304");
            EXPECT(ok2.status == PairStatus::Ok);
            EXPECT(ok2.paired);
            EXPECT_EQ(ok2.permissions, PERM_VIEW_ONLY);
            EXPECT_EQ(store.clientCount(), size_t{2});
        }

        {
            TEST("1-guess PIN burn and exponential backoff lockout stop brute force");
            FakeClock clock;
            GameStreamTrustStore store;
            EXPECT(store.initialize());
            GameStreamPairing pairing(store, [&] { return clock(); });
            const auto attacker = makeClient("atk-1", "BruteForcer");

            const std::array<uint32_t, 6> expectedWaits = {2U, 4U, 8U, 16U, 32U, 60U};
            for (const uint32_t expectedWait : expectedWaits) {
                EXPECT(pairing.openPinWindow("7391", 120));
                auto res = runFivePhaseClient(pairing, attacker, "10.0.0.99", "0000");
                EXPECT(res.status == PairStatus::PinBurned);
                EXPECT_EQ(res.retryAfterSec, expectedWait);
                EXPECT(!pairing.isPinWindowOpen()); // Burned on first wrong guess!

                // Immediate retry during backoff is locked out.
                EXPECT(pairing.openPinWindow("7391", 120));
                auto locked = runFivePhaseClient(pairing, attacker, "10.0.0.99", "7391");
                EXPECT(locked.status == PairStatus::LockedOut);
                EXPECT(locked.retryAfterSec > 0U);

                clock.advanceSec(static_cast<int64_t>(expectedWait) + 1);
            }
            EXPECT_EQ(store.clientCount(), size_t{0});
        }

        {
            TEST("forged client RSA signature in Phase 4 burns PIN and rejects pairing");
            FakeClock clock;
            GameStreamTrustStore store;
            EXPECT(store.initialize());
            GameStreamPairing pairing(store, [&] { return clock(); });
            const auto badClient = makeClient("bad-sig", "Spoofer");

            EXPECT(pairing.openPinWindow("1357", 120));
            auto res = runFivePhaseClient(pairing, badClient, "10.0.0.7", "1357", true);
            EXPECT(res.status == PairStatus::PinBurned);
            EXPECT(!pairing.isPinWindowOpen());
            EXPECT_EQ(store.clientCount(), size_t{0});
        }

        {
            TEST("Apollo OTP pairing succeeds once and burns on wrong passphrase");
            FakeClock clock;
            GameStreamTrustStore store;
            EXPECT(store.initialize());
            GameStreamPairing pairing(store, [&] { return clock(); });
            const auto artemis = makeClient("art-1", "Artemis Handheld");

            std::array<uint8_t, 16> salt{};
            for (size_t i = 0; i < 16U; ++i) { salt[i] = static_cast<uint8_t>(0xA0U + i); }
            const std::string certHex = toHexUpper(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(artemis.id.certPem.data()),
                artemis.id.certPem.size()));
            const auto clientSig = signRsaSha256(artemis.id.keyPem, salt);
            EXPECT(clientSig.has_value());

            // Wrong passphrase burns OTP window on 1st attempt.
            EXPECT(pairing.openOtpWindow("6543", "correct-horse", 120));
            const auto wrongProof =
                GameStreamPairing::deriveApolloOtpProof("6543", "wrong-pass", salt);
            auto burned = pairing.handleApolloOtpPair(
                "192.168.1.88", artemis.uuid, artemis.name, toHexUpper(salt), certHex,
                toHexUpper(wrongProof), toHexUpper(*clientSig));
            EXPECT(burned.status == PairStatus::PinBurned);
            EXPECT(!pairing.isOtpWindowOpen());

            clock.advanceSec(5);
            EXPECT(pairing.openOtpWindow("6543", "correct-horse", 120));
            const auto goodProof =
                GameStreamPairing::deriveApolloOtpProof("6543", "correct-horse", salt);
            auto ok = pairing.handleApolloOtpPair("192.168.1.88", artemis.uuid, artemis.name,
                                                  toHexUpper(salt), certHex, toHexUpper(goodProof),
                                                  toHexUpper(*clientSig));
            EXPECT(ok.status == PairStatus::Ok);
            EXPECT(ok.paired);
            EXPECT_EQ(ok.permissions, PERM_ALL);
            EXPECT(!pairing.isOtpWindowOpen()); // Single-use OTP burned on success!
            EXPECT(store.findByUuid(artemis.uuid).has_value());
        }

        {
            TEST("H9b: pairing backoff table caps tracked IPs at 64 under multi-IP flood");
            FakeClock clock;
            GameStreamTrustStore store;
            EXPECT(store.initialize());
            GameStreamPairing pairing(store, [&] { return clock(); });
            const auto attacker = makeClient("atk-flood", "Flooder");
            for (int i = 0; i < 80; ++i) {
                clock.advanceSec(65);
                EXPECT(pairing.openPinWindow("7391", 120));
                const std::string ip = "10.0.1." + std::to_string(i + 1);
                auto res = runFivePhaseClient(pairing, attacker, ip, "0000");
                EXPECT(res.status == PairStatus::PinBurned);
            }
            EXPECT_EQ(pairing.trackedBackoffIpCount(), size_t{64});
        }

        testDestructionWipesOpenWindows();
        testNoKeyIsLeftBehind();
        testDestructionWipesAPairingThatIsHalfway();
        testLockedOutAtEveryStep();
        testOtpSignedByAnother();

        satellite::test::removeTestDir(tmpDir);
    });
}
