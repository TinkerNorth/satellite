// SPDX-License-Identifier: LGPL-3.0-or-later
// Portable suite for net/pin_rotation.{h,cpp}, the D11 hoist of the logic the
// three platform crypto.cpp files used to triplicate: PIN rotation semantics,
// the hex decoder (including the strict malformed-hex rejection the
// unification standardized on), CSPRNG string helpers, and the X25519
// pairing-key exchange. Runs on EVERY lane (Linux, MinGW, MSVC, macOS) so a
// platform can no longer drift its own copy — the platform suites keep their
// own PIN tests as integration proof through "crypto.h".
//
// PIN time travel goes through the backdateClockForTest seam
// (SATELLITE_BUILD_TESTS), never real sleeps. Collision note (same as the
// platform suites): a re-mint draws 4 random digits, so assertions that "the
// old PIN stopped working" are gated on the mint actually differing.
#include "../src/net/pin_rotation.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <memory>
#include <new>
#include <string>
#include <string_view>

#include "given_back_memory.h"
#include "test_util.h"

// Returns a 4-digit PIN guaranteed != both snapshot PINs (flips the first
// digit of current; if that collides with previous, flips one more step).
static std::string wrongPinFor(const PinSnapshot& s) {
    std::string w(s.currentPin.view());
    for (int step = 1; step <= 2; step++) {
        w[0] = static_cast<char>('0' + ((s.currentPin[0] - '0') + step) % 10);
        if (w != s.previousPin.view()) return w;
    }
    return w;
}

static void testRandomHelpers() {
    TEST("randomHex: length and charset");
    std::string h = randomHex(8);
    EXPECT_EQ(h.size(), size_t{16});
    EXPECT(h.find_first_not_of("0123456789abcdef") == std::string::npos);

    TEST("randomHex: draws fresh bytes per call");
    EXPECT(randomHex(8) != h);

    TEST("randomHex: zero bytes is empty");
    EXPECT_EQ(randomHex(0), std::string(""));

    TEST("randomDigits: length and charset");
    std::string d = randomDigits(4);
    EXPECT_EQ(d.size(), size_t{4});
    EXPECT(d.find_first_not_of("0123456789") == std::string::npos);

    TEST("randomDigits: zero-length is empty");
    EXPECT_EQ(randomDigits(0), std::string(""));
}

static void testHexDecoder() {
    TEST("hexDecode: decodes every byte value hexEncode writes");
    uint8_t all[256];
    for (int i = 0; i < 256; i++) all[i] = static_cast<uint8_t>(i);
    uint8_t back[256] = {0};
    EXPECT(hexDecode(hexEncode(all, sizeof(all)), back, sizeof(back)));
    EXPECT_EQ(std::memcmp(back, all, sizeof(all)), 0);

    TEST("hexDecode: roundtrip of hexEncode");
    uint8_t out[4] = {0};
    EXPECT(hexDecode("000fa5ff", out, sizeof(out)));
    EXPECT_EQ((int)out[0], 0x00);
    EXPECT_EQ((int)out[1], 0x0f);
    EXPECT_EQ((int)out[2], 0xa5);
    EXPECT_EQ((int)out[3], 0xff);

    TEST("hexDecode: uppercase accepted");
    uint8_t up[2] = {0};
    EXPECT(hexDecode("A5FF", up, sizeof(up)));
    EXPECT_EQ((int)up[0], 0xa5);
    EXPECT_EQ((int)up[1], 0xff);

    TEST("hexDecode: wrong length rejected");
    uint8_t two[2] = {0};
    EXPECT(!hexDecode("abc", two, sizeof(two)));
    EXPECT(!hexDecode("", two, sizeof(two)));

    TEST("hexDecode: non-hex rejected");
    uint8_t two2[2] = {0};
    EXPECT(!hexDecode("zz00", two2, sizeof(two2)));

    TEST("hexDecode: strict — a valid digit followed by junk is rejected");
    // The pre-hoist POSIX sscanf("%02x") copies accepted "0g" as 0x00; the
    // unified parser must reject every malformed pair, wherever the junk sits.
    uint8_t strict[2] = {0};
    EXPECT(!hexDecode("0gff", strict, sizeof(strict)));
    EXPECT(!hexDecode("ff0g", strict, sizeof(strict)));
    EXPECT(!hexDecode(" 1ff", strict, sizeof(strict))); // sscanf skipped spaces
}

static void testKeyExchange() {
    TEST("generateKeyPair: distinct non-zero keys per call");
    uint8_t pk1[32], sk1[32], pk2[32], sk2[32];
    generateKeyPair(pk1, sk1);
    generateKeyPair(pk2, sk2);
    EXPECT(hexEncode(pk1, 32) != hexEncode(pk2, 32));
    EXPECT(hexEncode(pk1, 32) != std::string(64, '0'));

    TEST("computeSharedKey: server derivation matches the client's tx key");
    uint8_t serverPk[32], serverSk[32], clientPk[32], clientSk[32];
    generateKeyPair(serverPk, serverSk);
    generateKeyPair(clientPk, clientSk);
    uint8_t shared[32];
    EXPECT(computeSharedKey(shared, clientPk, serverSk, serverPk));
    uint8_t rx[32], tx[32];
    EXPECT(crypto_kx_client_session_keys(rx, tx, clientPk, clientSk, serverPk) == 0);
    EXPECT_EQ(hexEncode(shared, 32), hexEncode(tx, 32));

    TEST("computeSharedKey: rejects a low-order/degenerate client key");
    uint8_t zeroPk[32] = {};
    uint8_t out[32];
    EXPECT(!computeSharedKey(out, zeroPk, serverSk, serverPk));
}

// ---- PIN rotation semantics (ported from the macOS platform suite so the
// shared TU carries the coverage on every lane) ------------------------------

static void testPinSnapshotInitial() {
    PinRotation pins;
    PinSnapshot closed = pins.snapshot();
    TEST("snapshot: pairing window is closed by default (no always-live PIN)");
    EXPECT(closed.state == PinState::PinClosed);
    EXPECT(!closed.windowOpen);
    EXPECT_EQ(closed.currentPin, std::string(""));
    EXPECT_EQ(closed.previousPin, std::string(""));
    EXPECT_EQ(closed.secondsRemaining, 0);

    PinSnapshot s = pins.openWindow(4);
    TEST("openWindow(4): emits a 4-digit PIN, 128-bit QR secret, and 120 s countdown");
    EXPECT(s.state == PinState::PinActive);
    EXPECT(s.windowOpen);
    EXPECT_EQ(s.currentPin.size(), size_t{4});
    EXPECT(s.currentPin.view().find_first_not_of("0123456789") == std::string_view::npos);
    EXPECT_EQ(s.qrSecret.size(), size_t{32});
    EXPECT(s.secondsRemaining > 0 && s.secondsRemaining <= 120);

    TEST("openWindow(6): supports 6-digit PINs");
    PinSnapshot s6 = pins.openWindow(6);
    EXPECT_EQ(s6.currentPin.size(), size_t{6});
    EXPECT_EQ(s6.pinDigits, 6);
    EXPECT(s6.currentPin.view().find_first_not_of("0123456789") == std::string_view::npos);

    TEST("buildQrPairingUri: emits v7 contract parameters");
    const std::string uri =
        buildQrPairingUri("192.168.1.20", 9443, "abcdef0123456789", s6.qrSecret,
                          "0123456789abcdef0123456789abcdef", "AA:BB:CC:DD:EE:FF");
    EXPECT(uri.find(
               "dish://pair?v=7&mid=0123456789abcdef0123456789abcdef&ip=192.168.1.20&port=9443") ==
           0);
    EXPECT(uri.find("&fp=abcdef0123456789") != std::string::npos);
    EXPECT(uri.find("&s=" + std::string(s6.qrSecret.view())) != std::string::npos);
    EXPECT(uri.find("&mac=AA:BB:CC:DD:EE:FF") != std::string::npos);

    TEST("buildQrPairingUri: percent-encodes query delimiters to prevent parameter injection");
    const std::string encoded = buildQrPairingUri("192.168.1.20&x=1", 9443, "fp#frag", "sec%20ret",
                                                  "mid=evil", "AA:BB:CC:DD:EE:FF");
    EXPECT(encoded.find("&mid=mid%3Devil") != std::string::npos);
    EXPECT(encoded.find("&ip=192.168.1.20%26x%3D1") != std::string::npos);
    EXPECT(encoded.find("&fp=fp%23frag") != std::string::npos);
    EXPECT(encoded.find("&s=sec%2520ret") != std::string::npos);
}

static void testPinRotationKeepsPrevious() {
    PinRotation pins;
    PinSnapshot before = pins.openWindow(4);

    // 125 s past open: 120 s window has expired, window closes with no fallback PIN.
    pins.backdateClockForTest(125);
    PinSnapshot after = pins.snapshot();

    TEST("window expiry: closes cleanly after 120 s and clears PIN and QR secret");
    EXPECT(after.state == PinState::PinClosed);
    EXPECT(!after.windowOpen);
    EXPECT_EQ(after.currentPin, std::string(""));
    EXPECT_EQ(after.qrSecret, std::string(""));
    EXPECT_EQ(after.secondsRemaining, 0);
    EXPECT(!pins.verify(before.currentPin));
}

static void testPinStaleRotationDropsPrevious() {
    PinRotation pins;
    PinSnapshot s = pins.openWindow(4);
    TEST("closeWindow: explicitly shuts the pairing window immediately");
    pins.closeWindow();
    PinSnapshot closed = pins.snapshot();
    EXPECT(closed.state == PinState::PinClosed);
    EXPECT(!closed.windowOpen);
    EXPECT(!pins.verify(s.currentPin));
    EXPECT(pins.verifyQrSecret(s.qrSecret, "10.0.0.1").status == PinVerifyStatus::WindowClosed);
}

static void testVerifyPinConsumesAndFlashes() {
    PinRotation pins;
    PinSnapshot s = pins.openWindow(4);

    TEST("verify: accepts the current PIN and closes the window");
    EXPECT(pins.verify(s.currentPin));
    EXPECT(!pins.isWindowOpen());

    TEST("verify: a consumed PIN cannot be replayed");
    EXPECT(!pins.verify(s.currentPin));

    TEST("snapshot: flashes PinPaired right after a pair");
    PinSnapshot paired = pins.snapshot();
    EXPECT(paired.state == PinState::PinPaired);

    TEST("snapshot: PinPaired flash decays back to PinClosed");
    pins.backdateClockForTest(6); // PIN_PAIRED_HOLD_SEC is 5
    PinSnapshot decayed = pins.snapshot();
    EXPECT(decayed.state == PinState::PinClosed);

    TEST("verifyQrSecret: single-use 128-bit secret succeeds once and closes window");
    PinSnapshot q = pins.openWindow(4);
    EXPECT(pins.verifyQrSecret(q.qrSecret, "192.168.1.5").status == PinVerifyStatus::Ok);
    EXPECT(pins.verifyQrSecret(q.qrSecret, "192.168.1.5").status == PinVerifyStatus::WindowClosed);

    TEST(
        "SPAKE2+: 2-step client and server derive identical 32-byte key + wrong confirm burns PIN");
    PinSnapshot p = pins.openWindow(6);
    const std::string fp = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    std::string clientStateHex, msg1Hex;
    EXPECT(pakeSpake2PlusClientInit(p.currentPin, fp, clientStateHex, msg1Hex));
    Spake2PlusServerResult srv;
    EXPECT(pins.beginPake("spake2plus-x25519", msg1Hex, "dev-pake", "PAKE", fp, "192.168.1.8", srv)
               .status == PinVerifyStatus::Ok);
    EXPECT(srv.ok);
    EXPECT(!srv.pakeSessionId.empty());
    // Step 1 alone must NOT close the window or mark PinPaired!
    EXPECT(pins.isWindowOpen());
    std::string clientKeyHex, confirmClientHex;
    EXPECT(pakeSpake2PlusClientFinish(p.currentPin, fp, clientStateHex, srv.msg2Hex, srv.confirmHex,
                                      clientKeyHex, &confirmClientHex));
    EXPECT_EQ(clientKeyHex.size(), size_t{64});
    EXPECT_EQ(confirmClientHex.size(), size_t{64});
    satellite::SecretText confirmedKeyHex;
    EXPECT(pins.confirmPake("spake2plus-x25519", srv.pakeSessionId, confirmClientHex, "dev-pake",
                            fp, "192.168.1.8", confirmedKeyHex)
               .status == PinVerifyStatus::Ok);
    EXPECT_EQ(confirmedKeyHex, clientKeyHex);
    EXPECT(!pins.isWindowOpen());

    // Wrong confirmClient burns the PIN immediately and enforces backoff!
    PinSnapshot p2 = pins.openWindow(6);
    std::string badState, badMsg1;
    EXPECT(pakeSpake2PlusClientInit("000000", fp, badState, badMsg1));
    Spake2PlusServerResult srv2;
    EXPECT(pins.beginPake("spake2plus-x25519", badMsg1, "dev-bad", "Bad", fp, "192.168.1.9", srv2)
               .status == PinVerifyStatus::Ok);
    satellite::SecretText dummyKey;
    const PinVerifyResult badConfirm =
        pins.confirmPake("spake2plus-x25519", srv2.pakeSessionId, std::string(64, '0'), "dev-bad",
                         fp, "192.168.1.9", dummyKey);
    EXPECT(badConfirm.status == PinVerifyStatus::PinBurned);
    EXPECT(!pins.isWindowOpen());
    EXPECT(dummyKey.empty());
}

static void testPinRejectsWrongGuesses() {
    PinRotation pins;
    PinSnapshot s = pins.openWindow(4);

    TEST("verifyPin: first wrong guess burns the PIN immediately and enforces 2 s backoff");
    const PinVerifyResult r1 = pins.verifyPin(wrongPinFor(s), "192.168.1.99");
    EXPECT(r1.status == PinVerifyStatus::PinBurned);
    EXPECT_EQ(r1.retryAfterSec, 2);
    EXPECT(!pins.isWindowOpen());
    EXPECT(pins.snapshot().state == PinState::PinBurned);

    TEST("verifyPin: the burned PIN no longer works even immediately after");
    const PinVerifyResult r2 = pins.verifyPin(s.currentPin, "192.168.1.99");
    EXPECT(r2.status == PinVerifyStatus::Backoff);
    EXPECT(r2.retryAfterSec >= 1);
}

static void testPinBurnsAfterMaxFails() {
    PinRotation pins;

    TEST("burn: repeated wrong guesses escalate exponential backoff 2 -> 4 -> 8 -> 16 -> 32 -> 60 "
         "s");
    const int expected[] = {2, 4, 8, 16, 32, 60, 60};
    for (const int expectedSec : expected) {
        pins.backdateClockForTest(120);
        pins.openWindow(4);
        const PinVerifyResult r = pins.verifyPin("99999", "10.0.0.42");
        EXPECT(r.status == PinVerifyStatus::PinBurned);
        EXPECT_EQ(r.retryAfterSec, expectedSec);
    }
}

static void testEachRotationOwnsItsState() {
    PinRotation first;
    PinRotation second;
    const PinSnapshot a = first.openWindow(4);
    const PinSnapshot b = second.openWindow(4);

    TEST("PinRotation: a pair on one rotation leaves another's PIN and window alone");
    EXPECT(first.verify(a.currentPin));
    const PinSnapshot after = second.snapshot();
    EXPECT_EQ(after.currentPin, b.currentPin);
    EXPECT(after.state == PinState::PinActive);

    TEST("PinRotation: wrong guess on one rotation does not burn another's PIN");
    first.openWindow(4);
    EXPECT(first.verifyPin("99999", "10.0.0.1").status == PinVerifyStatus::PinBurned);
    EXPECT_EQ(second.snapshot().currentPin, b.currentPin);
    EXPECT(second.snapshot().state == PinState::PinActive);
}

static void testDestructionWipesAnOpenWindow() {
    TEST("~PinRotation: the PIN of a window still open is wiped from freed memory (and never "
         "held in inline SSO storage)");
    auto pins = std::make_unique<PinRotation>();
    const std::string pin(pins->openWindow(6).currentPin.view());
    EXPECT_EQ(pin.size(), size_t{6});
    const satellite::test::GivenBackMemory watched(pin);
    pins.reset();
    EXPECT_EQ(watched.blocksWithTheSecret(), 0);
}

using satellite::test::GivenBackMemory;

static void testWatchOverMemory() {
    TEST("the watch over memory that is given back sees a secret in it");
    const std::string secret(40, 's');
    const GivenBackMemory watched(secret);
    void* const block = ::operator new(100);
    std::memcpy(static_cast<char*>(block) + 50, secret.data(), secret.size());
    ::operator delete(block);
    EXPECT_EQ(watched.blocksWithTheSecret(), GivenBackMemory::isWatched() ? 1 : 0);
}

// The first half of a handshake. The key it ends in is returned: the client has it by then, and
// Satellite hands it to nobody yet.
static std::string beginAPake(PinRotation& pins, Spake2PlusServerResult& answer) {
    const std::string channel(64, 'c');
    const std::string pin(pins.openWindow(6).currentPin.view());
    std::string state;
    std::string message;
    std::string key;
    EXPECT(pakeSpake2PlusClientInit(pin, channel, state, message));
    EXPECT(pins.beginPake("spake2plus-x25519", message, "dev", "TV", channel, "192.168.1.8", answer)
               .status == PinVerifyStatus::Ok);
    EXPECT(pakeSpake2PlusClientFinish(pin, channel, state, answer.msg2Hex, answer.confirmHex, key));
    return key;
}

static void testAnswerOfAPakeHasNoKey() {
    TEST("beginPake: the key is not in the answer, nor in the memory that the answer gives back");
    PinRotation pins;
    auto answer = std::make_unique<Spake2PlusServerResult>();
    const std::string key = beginAPake(pins, *answer);
    EXPECT_EQ(key.size(), size_t{64});
    EXPECT(answer->sharedKeyHex.empty());
    const GivenBackMemory watched(key);
    answer.reset();
    EXPECT_EQ(watched.blocksWithTheSecret(), 0);
}

static void testDestructionWipesWhatItHasElsewhere() {
    const auto blocksLeft = [](std::string (*secretOf)(PinRotation&)) {
        auto pins = std::make_unique<PinRotation>();
        const std::string secret = secretOf(*pins);
        const GivenBackMemory watched(secret);
        pins.reset();
        return watched.blocksWithTheSecret();
    };
    TEST("~PinRotation: the QR secret of an open window is wiped");
    EXPECT_EQ(blocksLeft([](PinRotation& pins) {
                  return std::string(pins.openWindow(4).qrSecret.view());
              }),
              0);

    TEST("~PinRotation: the key of a handshake that is halfway is wiped");
    EXPECT_EQ(blocksLeft([](PinRotation& pins) {
                  Spake2PlusServerResult answer;
                  return beginAPake(pins, answer);
              }),
              0);
}

static void testForgetDevicePurgesAndWipesStagedPake() {
    TEST("X-18: PinRotation::forgetDevice purges and wipes staged SPAKE2+ state for one device");
    PinRotation pins;
    const std::string pin(pins.openWindow(6).currentPin.view());
    const std::string channel = "deadbeef";

    std::string stateA, msg1A;
    EXPECT(pakeSpake2PlusClientInit(pin, channel, stateA, msg1A));
    Spake2PlusServerResult srvA;
    EXPECT(pins.beginPake("spake2plus-x25519", msg1A, "dev-forget", "PhoneA", channel,
                          "192.168.1.10", srvA)
               .status == PinVerifyStatus::Ok);
    std::string keyA, confirmA;
    EXPECT(pakeSpake2PlusClientFinish(pin, channel, stateA, srvA.msg2Hex, srvA.confirmHex, keyA,
                                      &confirmA));

    std::string stateB, msg1B;
    EXPECT(pakeSpake2PlusClientInit(pin, channel, stateB, msg1B));
    Spake2PlusServerResult srvB;
    EXPECT(pins.beginPake("spake2plus-x25519", msg1B, "dev-keep", "PhoneB", channel, "192.168.1.11",
                          srvB)
               .status == PinVerifyStatus::Ok);
    std::string keyB, confirmB;
    EXPECT(pakeSpake2PlusClientFinish(pin, channel, stateB, srvB.msg2Hex, srvB.confirmHex, keyB,
                                      &confirmB));

    {
        const GivenBackMemory watched(keyA);
        EXPECT_EQ(pins.forgetDevice("dev-forget"), size_t{1});
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }
    EXPECT_EQ(pins.forgetDevice("dev-forget"), size_t{0});

    // Other device's staged PAKE remains intact and can still confirm.
    satellite::SecretText confirmedB;
    EXPECT(pins.confirmPake("spake2plus-x25519", srvB.pakeSessionId, confirmB, "dev-keep", channel,
                            "192.168.1.11", confirmedB)
               .status == PinVerifyStatus::Ok);
    EXPECT_EQ(confirmedB, keyB);
}

int main() {
    return satellite::test::runMain("test_pin_rotation", []() -> int {
        std::cout << "Running PIN rotation / shared-crypto-helper tests...\n\n";

        if (!sodiumInit()) {
            std::cerr << "sodium init failed\n";
            return 1;
        }
        TEST("sodiumInit: idempotent");
        EXPECT(sodiumInit());

        testRandomHelpers();
        testEachRotationOwnsItsState();
        testHexDecoder();
        testKeyExchange();
        testPinSnapshotInitial();
        testPinRotationKeepsPrevious();
        testPinStaleRotationDropsPrevious();
        testVerifyPinConsumesAndFlashes();
        testPinRejectsWrongGuesses();
        testPinBurnsAfterMaxFails();
        testDestructionWipesAnOpenWindow();
        testWatchOverMemory();
        testAnswerOfAPakeHasNoKey();
        testDestructionWipesWhatItHasElsewhere();
        testForgetDevicePurgesAndWipesStagedPake();
        return 0;
    });
}
