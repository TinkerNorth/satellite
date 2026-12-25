// SPDX-License-Identifier: LGPL-3.0-or-later
// Whether a device proved that it is a genuine Cast device: every way to fail, with
// certificates made here, and the authorities this program carries.
#include "cast_test_chain.h"

#include "net/cast_certificates.h"
#include "net/cast_device_auth.h"
#include "net/cast_roots.h"
#include "test_util.h"

#include <openssl/pem.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;

namespace {

struct Case {
    const char* what;
    AuthFault expected;
    void (*change)(Proof&);
};

void check(const Keys& keys, const std::vector<Case>& cases) {
    for (const Case& one : cases) {
        Proof proof(keys);
        one.change(proof);
        const AuthFault fault = proof.judge();
        EXPECT_TELLING(fault == one.expected, one.what << ": " << authFaultText(fault));
    }
}

void saySha1(Proof& p) {
    p.digest = EVP_sha1;
    p.hash = 0;
}

void aGenuineDeviceProvesItself(const Keys& keys) {
    TEST("a genuine device proves itself, with either hash a device may use");
    check(keys, {
                    {"SHA-256", AuthFault::None, [](Proof&) {}},
                    {"SHA-1", AuthFault::None, saySha1},
                    {"SHA-1 when it names no hash", AuthFault::None,
                     [](Proof& p) {
                         saySha1(p);
                         p.hash.reset();
                     }},
                    {"PKCS #1 v1.5 by its number", AuthFault::None, [](Proof& p) { p.scheme = 1; }},
                    {"no scheme in particular", AuthFault::None, [](Proof& p) { p.scheme = 0; }},
                });
}

void onlyOneSchemeIsTaken(const Keys& keys) {
    TEST("a signature made in another way, or called what it is not, is refused");
    check(keys,
          {
              {"PSS", AuthFault::Scheme, [](Proof& p) { p.scheme = 2; }},
              {"a hash nobody has", AuthFault::Scheme, [](Proof& p) { p.hash = 2; }},
              {"SHA-512 called SHA-256", AuthFault::Signature,
               [](Proof& p) { p.digest = EVP_sha512; }},
              {"SHA-1 called SHA-256", AuthFault::Signature, [](Proof& p) { p.digest = EVP_sha1; }},
          });
}

void theSignatureBindsNonceAndConnection(const Keys& keys) {
    TEST("the signature is over this nonce and over this connection");
    check(keys, {
                    {"another nonce, by its name", AuthFault::Nonce,
                     [](Proof& p) {
                         p.nonceSigned.back() ^= 1U;
                         p.nonceSaid = p.nonceSigned;
                     }},
                    {"another nonce under the name of this one", AuthFault::Signature,
                     [](Proof& p) { p.nonceSigned.back() ^= 1U; }},
                    {"no nonce", AuthFault::Nonce, [](Proof& p) { p.nonceSaid.reset(); }},
                    {"a nonce cut short", AuthFault::Nonce,
                     [](Proof& p) {
                         p.nonceSigned.pop_back();
                         p.nonceSaid = p.nonceSigned;
                     }},
                    {"the certificate of another connection", AuthFault::Signature,
                     [](Proof& p) {
                         Recipe other = p.link;
                         other.serial = 2;
                         p.linkSigned =
                             issue(other, p.keys.link.get(), other.name, p.keys.link.get());
                     }},
                });
}

void someoneElsesCertificateProvesNothing(const Keys& keys) {
    TEST("a genuine device's certificate without its key proves nothing");
    const Proof genuine(keys);
    const Bytes covered = genuine.nonceSigned + genuine.linkDer();
    const Bytes answer =
        ProtoWriter{}
            .bytes(2, ProtoWriter{}
                          .bytes(1, signedWith(keys.stranger.get(), EVP_sha256, covered))
                          .bytes(2, genuine.deviceDer())
                          .bytes(3, genuine.betweenDer(0))
                          .bytes(5, genuine.nonce)
                          .number(6, 1)
                          .take())
            .take();
    EXPECT(judgeDevice({answer, genuine.linkDer(), genuine.nonce, NOW}, genuine.anchors()) ==
           AuthFault::Signature);
}

void theConnectionsOwnCertificateIsFresh(const Keys& keys) {
    TEST("the certificate of the connection is valid now, and for no more than four days");
    check(keys,
          {
              {"over", AuthFault::LinkDates,
               [](Proof& p) { p.link.dates = {NOW - 2 * DAY, NOW - 1}; }},
              {"not begun", AuthFault::LinkDates,
               [](Proof& p) { p.link.dates = {NOW + 1, NOW + 2 * DAY}; }},
              {"four days", AuthFault::None, [](Proof& p) { p.link.dates = {NOW, NOW + 4 * DAY}; }},
              {"four days and a second", AuthFault::LinkLifetime,
               [](Proof& p) { p.link.dates = {NOW, NOW + 4 * DAY + 1}; }},
          });
    const Proof proof(keys);
    for (const Bytes& unreadable : {Bytes{}, Bytes(100, 0x30)}) {
        EXPECT(judgeDevice({proof.answer(), unreadable, proof.nonce, NOW}, proof.anchors()) ==
               AuthFault::Unreadable);
    }
}

void everyCertificateIsValidNow(const Keys& keys) {
    TEST("a certificate that is over or has not begun is refused at each level below the root");
    check(keys, {
                    {"the device's is over", AuthFault::OutOfDate,
                     [](Proof& p) { p.device.dates = {NOW - YEAR, NOW - 1}; }},
                    {"the device's has not begun", AuthFault::OutOfDate,
                     [](Proof& p) { p.device.dates = {NOW + 1, NOW + YEAR}; }},
                    {"the one above is over", AuthFault::OutOfDate,
                     [](Proof& p) { p.between[0].recipe.dates = {NOW - YEAR, NOW - 1}; }},
                    {"the one above has not begun", AuthFault::OutOfDate,
                     [](Proof& p) { p.between[0].recipe.dates = {NOW + 1, NOW + 9 * YEAR}; }},
                    // Trusted for being carried here, as in Chrome, and not for its dates:
                    // another test says a year ahead that one of Google's runs out.
                    {"the root's is over", AuthFault::None,
                     [](Proof& p) { p.root.dates = {NOW - 9 * YEAR, NOW - 1}; }},
                });
}

void longCertificatesHoldForLonger(const Keys& keys) {
    TEST("certificates made for many years hold for fifteen more, as Google has it");
    const struct {
        const char* what;
        Validity device, above;
        AuthFault expected;
    } rows[] = {
        {"the one above is over",
         {NOW - 9 * YEAR, NOW + YEAR},
         {NOW - 10 * YEAR, NOW - YEAR},
         AuthFault::None},
        {"both are over",
         {NOW - 9 * YEAR, NOW - DAY},
         {NOW - 10 * YEAR, NOW - YEAR},
         AuthFault::None},
        {"over for sixteen years",
         {NOW - 26 * YEAR, NOW - 16 * YEAR},
         {NOW - 26 * YEAR, NOW - 16 * YEAR},
         AuthFault::OutOfDate},
        {"they never held at the same time",
         {NOW - 8 * YEAR, NOW + YEAR},
         {NOW - 20 * YEAR, NOW - 9 * YEAR},
         AuthFault::OutOfDate},
    };
    for (const auto& row : rows) {
        Proof proof(keys);
        proof.device.dates = row.device;
        proof.between[0].recipe.dates = row.above;
        const AuthFault fault = proof.judge();
        EXPECT_TELLING(fault == row.expected, row.what << ": " << authFaultText(fault));
    }
}

void theChainEndsAtAnAuthority(const Keys& keys) {
    TEST("a chain that ends at nobody this PC trusts is refused, whatever its names say");
    const CastAnchors trusted = Proof(keys).anchors();
    Proof namesake(keys);
    namesake.rootKey = keys.stranger.get();
    EXPECT(namesake.judge() == AuthFault::None);
    EXPECT(namesake.judgeBy(trusted) == AuthFault::UnknownRoot);
    namesake.sentBefore.push_back(namesake.rootDer());
    EXPECT(namesake.judgeBy(trusted) == AuthFault::UnknownRoot);

    Proof orphan(keys);
    orphan.between.clear();
    orphan.root.name = "Test Intermediate";
    EXPECT(orphan.judgeBy(trusted) == AuthFault::UnknownRoot);
    EXPECT(Proof(keys).judgeBy({}) == AuthFault::UnknownRoot);
}

Recipe& above(Proof& p) { return p.between[0].recipe; }

void everyIssuerMayCertify(const Keys& keys) {
    TEST("a certificate above the device's that may not certify it is refused");
    check(keys,
          {
              {"no authority", AuthFault::BadChain,
               [](Proof& p) { above(p).extensions[NID_basic_constraints] = "critical,CA:FALSE"; }},
              {"one that does not say it is an authority", AuthFault::BadChain,
               [](Proof& p) { above(p).extensions.erase(NID_basic_constraints); }},
              {"one whose key may not sign certificates", AuthFault::BadChain,
               [](Proof& p) { above(p).extensions[NID_key_usage] = "critical,cRLSign"; }},
              {"one that does not say what its key is for", AuthFault::None,
               [](Proof& p) { above(p).extensions.erase(NID_key_usage); }},
              {"one for servers", AuthFault::BadChain,
               [](Proof& p) { above(p).extensions[NID_ext_key_usage] = "serverAuth"; }},
              {"a short key", AuthFault::BadChain,
               [](Proof& p) { p.between[0].key = p.keys.small.get(); }},
              {"a demand nobody here knows", AuthFault::BadChain,
               [](Proof& p) { above(p).extensions[NID_issuer_alt_name] = "critical,DNS:a.test"; }},
              {"a remark nobody here knows", AuthFault::None,
               [](Proof& p) { above(p).extensions[NID_issuer_alt_name] = "DNS:a.test"; }},
              {"a root whose key may not sign certificates", AuthFault::BadChain,
               [](Proof& p) { p.root.extensions[NID_key_usage] = "critical,cRLSign"; }},
              {"a root that is no authority", AuthFault::BadChain,
               [](Proof& p) { p.root.extensions[NID_basic_constraints] = "critical,CA:FALSE"; }},
              {"signed with SHA-1", AuthFault::None, [](Proof& p) { above(p).digest = EVP_sha1; }},
              {"signed with SHA-512", AuthFault::None,
               [](Proof& p) { above(p).digest = EVP_sha512; }},
              {"signed with a hash no authority of theirs used", AuthFault::UnknownRoot,
               [](Proof& p) { above(p).digest = EVP_sha224; }},
          });
}

void anAuthorityStaysWithinItsLimits(const Keys& keys) {
    TEST("an authority certifies no deeper than its limit, and no name outside of it");
    check(keys,
          {
              {"a root with no room for one between", AuthFault::BadChain,
               [](Proof& p) {
                   p.root.extensions[NID_basic_constraints] = "critical,CA:TRUE,pathlen:0";
               }},
              {"a root with room for one between", AuthFault::None,
               [](Proof& p) {
                   p.root.extensions[NID_basic_constraints] = "critical,CA:TRUE,pathlen:1";
               }},
              {"a name it may certify", AuthFault::None,
               [](Proof& p) {
                   above(p).extensions[NID_name_constraints] = "critical,permitted;DNS:tv.test";
                   p.device.extensions[NID_subject_alt_name] = "DNS:one.tv.test";
               }},
              {"a name it may not certify", AuthFault::BadChain,
               [](Proof& p) {
                   above(p).extensions[NID_name_constraints] = "critical,permitted;DNS:tv.test";
                   p.device.extensions[NID_subject_alt_name] = "DNS:one.pc.test";
               }},
          });
}

void theDevicesOwnCertificateIsOneForADevice(const Keys& keys) {
    TEST("the certificate at the end is one for a device");
    check(keys,
          {
              {"it does not say what its key is for", AuthFault::NoDevice,
               [](Proof& p) { p.device.extensions.erase(NID_key_usage); }},
              {"its key may not sign", AuthFault::NoDevice,
               [](Proof& p) { p.device.extensions[NID_key_usage] = "critical,keyEncipherment"; }},
              {"it is for servers", AuthFault::NoDevice,
               [](Proof& p) { p.device.extensions[NID_ext_key_usage] = "serverAuth"; }},
              {"it is for anything", AuthFault::None,
               [](Proof& p) { p.device.extensions[NID_ext_key_usage] = "anyExtendedKeyUsage"; }},
              {"it does not say what it is for", AuthFault::None,
               [](Proof& p) { p.device.extensions.erase(NID_ext_key_usage); }},
              {"it has no name", AuthFault::NoDevice, [](Proof& p) { p.device.name.clear(); }},
              {"its key is short", AuthFault::NoDevice,
               [](Proof& p) { p.deviceKey = p.keys.small.get(); }},
              {"it demands what nobody here knows", AuthFault::NoDevice,
               [](Proof& p) { p.device.extensions[NID_issuer_alt_name] = "critical,DNS:a.test"; }},
          });
}

// One more authority between the root and the one above the device.
void addSecondAbove(Proof& p) {
    p.between.push_back(
        {authority("Test Upper", {NOW - 3 * YEAR, NOW + 7 * YEAR}, "critical,CA:TRUE,pathlen:1"),
         p.keys.stranger.get()});
}

void longerChainsAreFollowed(const Keys& keys) {
    TEST("a chain is followed through more than one authority, in any order they are sent");
    check(keys, {
                    {"two", AuthFault::None, addSecondAbove},
                    {"two, the upper one first", AuthFault::None,
                     [](Proof& p) {
                         addSecondAbove(p);
                         p.sentBefore.push_back(p.betweenDer(1));
                     }},
                    {"one with no room for the other", AuthFault::BadChain,
                     [](Proof& p) {
                         addSecondAbove(p);
                         p.between[1].recipe.extensions[NID_basic_constraints] =
                             "critical,CA:TRUE,pathlen:0";
                     }},
                    {"none at all", AuthFault::None, [](Proof& p) { p.between.clear(); }},
                    {"certificates that lead nowhere", AuthFault::None,
                     [](Proof& p) { p.sentBefore = {p.linkDer(), p.deviceDer(), p.rootDer()}; }},
                    {"one that cannot be read", AuthFault::Unreadable,
                     [](Proof& p) { p.sentBefore = {bytesOf("no certificate")}; }},
                    {"an expired twin of the one above", AuthFault::None,
                     [](Proof& p) {
                         Proof old(p.keys);
                         above(old).dates = {NOW - 2 * YEAR, NOW - YEAR};
                         p.sentBefore = {old.betweenDer(0)};
                     }},
                });
}

void manyWaysUpEndInTime(const Keys& keys) {
    TEST("sixteen authorities that certify one another are given up");
    Proof proof(keys);
    proof.between.clear();
    proof.rootKey = keys.intermediate.get();
    proof.root.name = "Test Ring";
    const Recipe ring =
        authority("Test Ring", {NOW - 2 * YEAR, NOW + 8 * YEAR}, "critical,CA:TRUE");
    for (uint64_t i = 0; i < MAX_INTERMEDIATES; i++) {
        Recipe one = ring;
        one.serial = i + 1;
        proof.sentBefore.push_back(
            issue(one, keys.intermediate.get(), ring.name, keys.intermediate.get()));
    }
    EXPECT(proof.judgeBy(Proof(keys).anchors()) == AuthFault::UnknownRoot);
}

constexpr const char* SOUND_ONLY = "1.3.6.1.4.1.11129.2.5.2";

void aDeviceForSoundAloneIsRefused(const Keys& keys) {
    TEST("a device certified for sound alone is refused, at whatever level that is said");
    check(keys, {
                    {"of the device", AuthFault::SoundOnly,
                     [](Proof& p) { p.device.extensions[NID_certificate_policies] = SOUND_ONLY; }},
                    {"of the one above", AuthFault::SoundOnly,
                     [](Proof& p) { above(p).extensions[NID_certificate_policies] = SOUND_ONLY; }},
                    {"of the root", AuthFault::SoundOnly,
                     [](Proof& p) { p.root.extensions[NID_certificate_policies] = SOUND_ONLY; }},
                    {"another policy", AuthFault::None,
                     [](Proof& p) {
                         p.device.extensions[NID_certificate_policies] = "1.3.6.1.4.1.11129.2.5.3";
                     }},
                });
}

ListRecipe& revoke(Proof& p) { return p.revocations.emplace(p.keys); }

void aRevokedCertificateIsRefused(const Keys& keys) {
    TEST("a device is refused when a list names any certificate of its chain");
    check(keys, {
                    {"a list that names nobody", AuthFault::None, [](Proof& p) { revoke(p); }},
                    {"the device's key", AuthFault::Revoked,
                     [](Proof& p) { revoke(p).keyHashes = {hashOfKey(p.deviceKey)}; }},
                    {"the key above", AuthFault::Revoked,
                     [](Proof& p) { revoke(p).keyHashes = {hashOfKey(p.between[0].key)}; }},
                    {"the root's key", AuthFault::Revoked,
                     [](Proof& p) { revoke(p).keyHashes = {hashOfKey(p.rootKey)}; }},
                    {"somebody else's key", AuthFault::None,
                     [](Proof& p) { revoke(p).keyHashes = {hashOfKey(p.keys.stranger.get())}; }},
                    {"the device's serial number", AuthFault::Revoked,
                     [](Proof& p) {
                         p.device.serial = 70;
                         revoke(p).serials = {{hashOfKey(p.between[0].key), 60, 70}};
                     }},
                    {"the next serial number", AuthFault::None,
                     [](Proof& p) {
                         p.device.serial = 70;
                         revoke(p).serials = {{hashOfKey(p.between[0].key), 71, 80}};
                     }},
                    {"the device's serial number, of another authority", AuthFault::None,
                     [](Proof& p) {
                         p.device.serial = 70;
                         revoke(p).serials = {{hashOfKey(p.rootKey), 60, 70}};
                     }},
                    {"the serial number of the one above", AuthFault::Revoked,
                     [](Proof& p) {
                         above(p).serial = 7;
                         revoke(p).serials = {{hashOfKey(p.rootKey), 7, 7}};
                     }},
                });
}

// Chrome takes a device that sends no list, or one that does not hold, as not revoked by it.
void aListThatDoesNotHoldIsNoList(const Keys& keys) {
    TEST("a list that nobody may have signed, or that is not in force, says nothing");
    const struct {
        const char* what;
        void (*change)(ListRecipe&, const Keys&);
    } rows[] = {
        {"over", [](ListRecipe& l, const Keys&) { l.dates = {NOW - 9 * DAY, NOW - 1}; }},
        {"not begun", [](ListRecipe& l, const Keys&) { l.dates = {NOW + 1, NOW + DAY}; }},
        {"signer over",
         [](ListRecipe& l, const Keys&) { l.signer.dates = {NOW - 9 * DAY, NOW - 1}; }},
        {"signer not begun",
         [](ListRecipe& l, const Keys&) { l.signer.dates = {NOW + 1, NOW + DAY}; }},
        {"signer nobody knows",
         [](ListRecipe& l, const Keys& keys) { l.rootKey = keys.stranger.get(); }},
        {"signer that is an authority for devices",
         [](ListRecipe& l, const Keys& keys) {
             l.root.name = "Test Root";
             l.rootKey = keys.root.get();
         }},
        {"signature of another",
         [](ListRecipe& l, const Keys& keys) { l.signingKey = keys.stranger.get(); }},
        {"signature with SHA-1", [](ListRecipe& l, const Keys&) { l.digest = EVP_sha1; }},
    };
    for (const auto& row : rows) {
        Proof proof(keys);
        ListRecipe& list = revoke(proof);
        list.keyHashes = {hashOfKey(proof.deviceKey)};
        EXPECT(proof.judge() == AuthFault::Revoked);
        row.change(list, keys);
        const AuthFault fault = proof.judge();
        EXPECT_TELLING(fault == AuthFault::None, row.what << ": " << authFaultText(fault));
    }
}

void theKnownListIsForGood(const Keys& keys) {
    TEST("the list this program carries counts long after its end");
    const Proof proof(keys);
    ListRecipe list(keys);
    list.dates = {NOW - 9 * YEAR, NOW - 8 * YEAR};
    list.keyHashes = {hashOfKey(proof.deviceKey)};
    CastAnchors anchors = proof.anchors();
    anchors.known = readRevocationList(list.bundle());
    EXPECT(anchors.known.has_value());
    EXPECT(proof.judgeBy(anchors) == AuthFault::Revoked);
}

void garbageIsRefused(const Keys& keys) {
    TEST("an answer of garbage, and an answer that is an error, are refused");
    const Proof proof(keys);
    const CastAnchors anchors = proof.anchors();
    const Bytes link = proof.linkDer();
    const auto judged = [&](const Bytes& answer) {
        return judgeDevice({answer, link, proof.nonce, NOW}, anchors);
    };
    EXPECT(judged({}) == AuthFault::Unreadable);
    EXPECT(judged(bytesOf("{\"type\":\"PONG\"}")) == AuthFault::Unreadable);
    EXPECT(judged(fromHex("1a02 0800")) == AuthFault::DeviceError);
    const Bytes noCertificate =
        ProtoWriter{}
            .bytes(2, ProtoWriter{}.bytes(1, Bytes(256, 7)).bytes(2, Bytes(700, 0x30)).take())
            .take();
    EXPECT(judged(noCertificate) == AuthFault::Unreadable);
}

void noByteOfAnAnswerCanBeChanged(const Keys& keys) {
    TEST("no byte of a right answer can be changed or left off");
    const Proof proof(keys);
    const CastAnchors anchors = proof.anchors();
    const Bytes link = proof.linkDer();
    const Bytes right = proof.answer();
    const auto isTaken = [&](const Bytes& answer) {
        return judgeDevice({answer, link, proof.nonce, NOW}, anchors) == AuthFault::None;
    };
    EXPECT(isTaken(right));
    for (size_t i = 0; i < right.size(); i++) {
        Bytes changed = right;
        changed[i] ^= static_cast<uint8_t>(1U << (i % 8));
        EXPECT_TELLING(!isTaken(changed), "a change at " << i << " of " << right.size());
        changed.resize(i);
        EXPECT_TELLING(!isTaken(changed), "the first " << i << " of " << right.size());
    }
}

int64_t secondsNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void theAuthoritiesAreGoogles() {
    TEST("the authorities this program carries are Google's three");
    const CastAnchors anchors = castAnchors();
    EXPECT_EQ(anchors.devices.size(), 2U);
    EXPECT_EQ(anchors.revocations.size(), 1U);
    const auto fingerprint = [](const Certificate& one) {
        Bytes hash(32);
        EXPECT(EVP_Digest(one.der.data(), one.der.size(), hash.data(), nullptr, EVP_sha256(),
                          nullptr) == 1);
        return toHex(hash);
    };
    std::vector<std::string> found;
    found.reserve(3);
    for (const Certificate& one : anchors.devices) found.push_back(fingerprint(one));
    for (const Certificate& one : anchors.revocations) found.push_back(fingerprint(one));
    EXPECT((found == std::vector<std::string>{
                         "809af14700b3fe2611ad597eb1584d6354313b64ccdb3390f097fa3e5826d6ca",
                         "caf6d1e37b532203e01a76bf07187bb731ccd38801565ab2211a2c0ab7f3bc46",
                         "8b77c60291f9d62764613083f49750b1c5caac2d9efbe5a28edf301f9d84831d"}));
}

// Eureka Root CA is the first to end, on 2032-12-12, so this fails from 2031-12-13 on. By
// then Google has published what follows it: see lib/VENDORED.md for where.
void theAuthoritiesHoldForAnotherYear() {
    TEST("no authority this program carries ends within a year");
    const CastAnchors anchors = castAnchors();
    const int64_t inAYear = secondsNow() + YEAR;
    for (const auto* group : {&anchors.devices, &anchors.revocations}) {
        for (const Certificate& one : *group) {
            EXPECT_TELLING(one.dates.untilS > inAYear,
                           "one ends " << (one.dates.untilS - secondsNow()) / DAY
                                       << " days from now");
        }
    }
}

void theKnownListIsGoogles() {
    TEST("the list this program carries was signed by Google, and names what it named");
    const CastAnchors anchors = castAnchors();
    EXPECT(anchors.known.has_value());
    if (!anchors.known) return;
    EXPECT(isInForce(*anchors.known, anchors.revocations, anchors.known->dates.fromS));
    EXPECT(!isInForce(*anchors.known, anchors.revocations, anchors.known->dates.untilS + 1));
    EXPECT(!isInForce(*anchors.known, anchors.devices, anchors.known->dates.fromS));
    EXPECT_EQ(anchors.known->keyHashes.size(), 13U);
    EXPECT_EQ(anchors.known->serials.size(), 2U);
}

std::string pemOf(const Bytes& der) {
    const satellite::net::BioHandle text(BIO_new(BIO_s_mem()));
    EXPECT(PEM_write_bio_X509(text.get(), read(der).x509.get()) == 1);
    const char* begin = nullptr;
    const long size = BIO_get_mem_data(text.get(), &begin);
    return {begin, static_cast<size_t>(size)};
}

void anExtraRootIsOneMoreAuthority(const Keys& keys) {
    TEST("a root named by a developer is trusted beside Google's, and only when it is named");
    const Proof standIn(keys);
    EXPECT(standIn.judgeBy(castAnchors()) == AuthFault::UnknownRoot);
    EXPECT(standIn.judgeBy(castAnchors("not a certificate")) == AuthFault::UnknownRoot);
    const CastAnchors withRoot = castAnchors(pemOf(standIn.rootDer()));
    EXPECT(standIn.judgeBy(withRoot) == AuthFault::None);
    EXPECT_EQ(withRoot.devices.size(), 3U);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_device_auth", [] {
        const Keys keys;
        aGenuineDeviceProvesItself(keys);
        onlyOneSchemeIsTaken(keys);
        theSignatureBindsNonceAndConnection(keys);
        someoneElsesCertificateProvesNothing(keys);
        theConnectionsOwnCertificateIsFresh(keys);
        everyCertificateIsValidNow(keys);
        longCertificatesHoldForLonger(keys);
        theChainEndsAtAnAuthority(keys);
        everyIssuerMayCertify(keys);
        anAuthorityStaysWithinItsLimits(keys);
        theDevicesOwnCertificateIsOneForADevice(keys);
        longerChainsAreFollowed(keys);
        manyWaysUpEndInTime(keys);
        aDeviceForSoundAloneIsRefused(keys);
        aRevokedCertificateIsRefused(keys);
        aListThatDoesNotHoldIsNoList(keys);
        theKnownListIsForGood(keys);
        garbageIsRefused(keys);
        noByteOfAnAnswerCanBeChanged(keys);
        theAuthoritiesAreGoogles();
        theAuthoritiesHoldForAnotherYear();
        theKnownListIsGoogles();
        anExtraRootIsOneMoreAuthority(keys);
    });
}
