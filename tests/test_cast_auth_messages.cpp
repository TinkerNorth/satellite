// SPDX-License-Identifier: LGPL-3.0-or-later
// The challenge, its answer and the revocation list as bytes, and the rules on dates.
#include "cast_test_support.h"

#include "core/cast/device_auth.h"
#include "test_util.h"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;

namespace {

constexpr int64_t DAY = 86'400;
constexpr int64_t YEAR = 365 * DAY;
constexpr int64_t NOW = 1'800'000'000; // in January 2027

void theChallengeHasExactlyTheseBytes() {
    TEST("the challenge is a nonce of sixteen bytes and asks for SHA-256");
    AuthNonce nonce{};
    for (size_t i = 0; i < nonce.size(); i++) nonce[i] = static_cast<uint8_t>(i + 1);
    EXPECT_EQ(toHex(encodeAuthChallenge(nonce)),
              toHex(fromHex("0a14 1210 0102030405060708090a0b0c0d0e0f10 1801")));
}

// AuthResponse: the fields named by their numbers.
struct Answer {
    std::optional<Bytes> signature = Bytes{1, 2};
    std::optional<Bytes> certificate = Bytes{3, 4};
    std::vector<Bytes> intermediates = {{5}, {6}};
    std::optional<uint64_t> scheme;
    std::optional<Bytes> nonce = Bytes{7, 7};
    std::optional<uint64_t> hash = 1;
    std::optional<Bytes> revocations = Bytes{8};

    Bytes response() const {
        ProtoWriter out;
        if (signature) out.bytes(1, *signature);
        if (certificate) out.bytes(2, *certificate);
        for (const Bytes& one : intermediates) out.bytes(3, one);
        if (scheme) out.number(4, *scheme);
        if (nonce) out.bytes(5, *nonce);
        if (hash) out.number(6, *hash);
        if (revocations) out.bytes(7, *revocations);
        return out.take();
    }
    Bytes message() const { return ProtoWriter{}.bytes(2, response()).take(); }
};

AuthFault read(const Bytes& payload) {
    AuthAnswer out;
    return readAuthAnswer(payload, out);
}

void anAnswerIsReadInFull() {
    TEST("an answer is read in full");
    AuthAnswer out;
    EXPECT(readAuthAnswer(Answer{}.message(), out) == AuthFault::None);
    EXPECT(out.signature == Bytes({1, 2}));
    EXPECT(out.certificate == Bytes({3, 4}));
    EXPECT(out.intermediates == std::vector<Bytes>({{5}, {6}}));
    EXPECT(out.nonce == Bytes({7, 7}));
    EXPECT(out.revocations == Bytes({8}));
    EXPECT(out.hash == SignatureHash::Sha256);
}

void whatAnAnswerLeavesOutHasItsDefault() {
    TEST("an answer that names no hash is signed with SHA-1, and one with no nonce has none");
    AuthAnswer out;
    Answer answer;
    answer.hash.reset();
    answer.nonce.reset();
    answer.revocations.reset();
    answer.intermediates.clear();
    EXPECT(readAuthAnswer(answer.message(), out) == AuthFault::None);
    EXPECT(out.hash == SignatureHash::Sha1);
    EXPECT(out.nonce.empty() && out.revocations.empty() && out.intermediates.empty());
}

void theSchemesADeviceMayUse() {
    TEST("a device signs with PKCS #1 v1.5 and SHA-1 or SHA-256, and no other way");
    const struct {
        std::optional<uint64_t> scheme;
        std::optional<uint64_t> hash;
        AuthFault fault;
    } rows[] = {
        {std::nullopt, 0, AuthFault::None}, // PKCS #1 v1.5 is what a missing scheme means
        {0, 1, AuthFault::None},            // unspecified
        {1, 0, AuthFault::None},
        {1, 1, AuthFault::None},
        {2, 1, AuthFault::Scheme}, // PSS
        {3, 1, AuthFault::Scheme},
        {1, 2, AuthFault::Scheme},
        {1, UINT64_MAX, AuthFault::Scheme},
    };
    for (const auto& row : rows) {
        Answer answer;
        answer.scheme = row.scheme;
        answer.hash = row.hash;
        EXPECT_TELLING(read(answer.message()) == row.fault,
                       "scheme " << row.scheme.value_or(99) << " hash " << row.hash.value_or(99));
    }
}

void aDeviceThatCannotSaysSo() {
    TEST("a device that answers with an error is told from one that answers nothing readable");
    const Bytes error = ProtoWriter{}.bytes(3, ProtoWriter{}.number(1, 2).take()).take();
    EXPECT(read(error) == AuthFault::DeviceError);
    EXPECT(read(error + Answer{}.message()) == AuthFault::DeviceError);
    EXPECT(read(ProtoWriter{}.bytes(3, Bytes{}).take()) == AuthFault::DeviceError);
}

void whatIsNoAnswerIsUnreadable() {
    TEST("what is no answer is unreadable");
    const auto without = [](auto change) {
        Answer answer;
        change(answer);
        return answer.message();
    };
    Answer crowded;
    crowded.intermediates.assign(MAX_INTERMEDIATES + 1, Bytes{1});
    const struct {
        const char* what;
        Bytes payload;
    } rows[] = {
        {"nothing", {}},
        {"a challenge", encodeAuthChallenge({})},
        {"no signature", without([](Answer& a) { a.signature.reset(); })},
        {"no certificate", without([](Answer& a) { a.certificate.reset(); })},
        {"an answer that is a number", ProtoWriter{}.number(2, 1).take()},
        {"an answer that ends early", fromHex("1205 0a0101")},
        {"one whose signature ends early", fromHex("1203 0a0501")},
        {"a hash that is bytes", ProtoWriter{}.bytes(2, fromHex("0a0101 120102 3200")).take()},
        {"garbage", Bytes(40, 0xFF)},
        {"more certificates than a chain has", crowded.message()},
    };
    for (const auto& row : rows) {
        EXPECT_TELLING(read(row.payload) == AuthFault::Unreadable,
                       row.what << ": " << authFaultText(read(row.payload)));
    }
    Answer full;
    full.intermediates.assign(MAX_INTERMEDIATES, Bytes{1});
    EXPECT(read(full.message()) == AuthFault::None);
}

void theLinksCertificateIsYoung() {
    TEST("the certificate of the link is valid now and for four days at most");
    const struct {
        const char* what;
        Validity link;
        AuthFault fault;
    } rows[] = {
        {"made a day ago for two", {NOW - DAY, NOW + DAY}, AuthFault::None},
        {"made this second", {NOW, NOW + 2 * DAY}, AuthFault::None},
        {"in its last second", {NOW - 2 * DAY, NOW}, AuthFault::None},
        {"four days left", {NOW, NOW + 4 * DAY}, AuthFault::None},
        {"a second more than four days", {NOW, NOW + 4 * DAY + 1}, AuthFault::LinkLifetime},
        {"a year", {NOW - DAY, NOW + YEAR}, AuthFault::LinkLifetime},
        {"valid in a second", {NOW + 1, NOW + DAY}, AuthFault::LinkDates},
        {"over since a second", {NOW - DAY, NOW - 1}, AuthFault::LinkDates},
        {"until the end of time", {NOW, INT64_MAX}, AuthFault::LinkLifetime},
    };
    for (const auto& row : rows) {
        EXPECT_TELLING(judgeLinkDates(row.link, NOW) == row.fault, row.what);
    }
}

void anOldDeviceIsGivenTime() {
    TEST("a chain made for more than five years is judged a week before it ran out");
    const Validity device{NOW - 11 * YEAR, NOW + 9 * YEAR};
    const Validity authority{NOW - 12 * YEAR, NOW - 2 * YEAR};
    EXPECT(graceTime(std::vector{device, authority}, NOW) == NOW - 2 * YEAR - 7 * DAY);

    // The device's own ran out, for the longest a device is given.
    const Validity spent{NOW - 25 * YEAR, NOW - 15 * YEAR};
    EXPECT(graceTime(std::vector{spent}, NOW) == NOW - 15 * YEAR - 7 * DAY);
}

void aChainThatIsTooOldGetsNone() {
    TEST("a chain that was made for less, or is too old, or is not out of date, gets no time");
    const Validity device{NOW - 11 * YEAR, NOW + 9 * YEAR};
    const struct {
        const char* what;
        std::vector<Validity> chain;
    } rows[] = {
        {"nothing", {}},
        {"nothing ran out", {device, {NOW - YEAR, NOW + 9 * YEAR}}},
        {"not valid yet", {device, {NOW + 1, NOW + 9 * YEAR}}},
        {"made for five years to the second", {device, {NOW - 7 * YEAR, NOW - 2 * YEAR}}},
        {"made for a year", {{NOW - 2 * YEAR, NOW - YEAR}}},
        {"another of it was made for a year",
         {device, {NOW - 12 * YEAR, NOW - YEAR}, {NOW - 2 * YEAR, NOW - YEAR}}},
        {"over for fifteen years and a second", {{NOW - 25 * YEAR, NOW - 15 * YEAR - 1}}},
        {"dates at the end of time", {{INT64_MIN, INT64_MAX}, {NOW - 9 * YEAR, NOW - DAY}}},
    };
    for (const auto& row : rows) {
        const auto time = graceTime(row.chain, NOW);
        EXPECT_TELLING(!time.has_value(), row.what << ": " << time.value_or(0));
    }
}

Bytes hashOf(uint8_t value) {
    Bytes out(32, value);
    return out;
}
Bytes keyA() { return hashOf(0xAA); }
Bytes keyB() { return hashOf(0xBB); }

struct List {
    uint64_t version = 0;
    uint64_t fromS = 100;
    uint64_t untilS = 200;
    std::vector<Bytes> keys = {keyA()};
    std::vector<SerialRange> serials = {{keyB(), 5, 9}};

    Bytes signedPart() const {
        ProtoWriter out;
        out.number(1, version).number(2, fromS).number(3, untilS);
        for (const Bytes& key : keys) out.bytes(4, key);
        for (const SerialRange& range : serials) {
            out.bytes(5, ProtoWriter{}
                             .bytes(1, range.issuerKeyHash)
                             .number(2, range.first)
                             .number(3, range.last)
                             .take());
        }
        return out.take();
    }
    Bytes crl() const {
        return ProtoWriter{}.bytes(1, signedPart()).bytes(2, Bytes{9}).bytes(3, Bytes{8}).take();
    }
};

Bytes bundleOf(std::initializer_list<Bytes> lists) {
    ProtoWriter out;
    for (const Bytes& list : lists) out.bytes(1, list);
    return out.take();
}

void aRevocationListIsReadInFull() {
    TEST("a revocation list is read in full, and names keys and serial numbers");
    const RevocationList list = need(readRevocationList(bundleOf({List{}.crl()})));
    EXPECT(list.signedPart == List{}.signedPart());
    EXPECT(list.signerCertificate == Bytes{9});
    EXPECT(list.signature == Bytes{8});
    EXPECT((list.dates == Validity{100, 200}));
    EXPECT(list.namesKey(keyA()) && !list.namesKey(keyB()));
    for (const auto& [serial, named] :
         {std::pair{4U, false}, std::pair{5U, true}, std::pair{9U, true}, std::pair{10U, false}}) {
        EXPECT_TELLING(list.namesSerial(keyB(), serial) == named, "serial " << serial);
        EXPECT(!list.namesSerial(keyA(), serial));
    }
}

void theFirstListThisPcKnowsIsTheOne() {
    TEST("the first list of a known version is the one that counts");
    List newer;
    newer.version = 1;
    List second;
    second.keys = {keyB()};
    const RevocationList list =
        need(readRevocationList(bundleOf({newer.crl(), List{}.crl(), second.crl()})));
    EXPECT(list.namesKey(keyA()) && !list.namesKey(keyB()));
    EXPECT(!readRevocationList(bundleOf({newer.crl()})).has_value());
}

void aDamagedListIsNone() {
    TEST("a damaged list is none");
    List backwards;
    backwards.serials = {{keyB(), 9, 5}};
    List endless;
    endless.untilS = UINT64_MAX;
    const Bytes whole = bundleOf({List{}.crl()});
    const struct {
        const char* what;
        Bytes bundle;
    } rows[] = {
        {"nothing", {}},
        {"garbage", Bytes(30, 0xFF)},
        {"a list that ends early", Bytes(whole.begin(), whole.end() - 1)},
        {"no signer",
         bundleOf({ProtoWriter{}.bytes(1, List{}.signedPart()).bytes(3, keyA()).take()})},
        {"no signature",
         bundleOf({ProtoWriter{}.bytes(1, List{}.signedPart()).bytes(2, keyA()).take()})},
        {"nothing signed", bundleOf({ProtoWriter{}.bytes(2, keyA()).bytes(3, keyA()).take()})},
        {"a range that runs backwards", bundleOf({backwards.crl()})},
        {"dates past the end of time", bundleOf({endless.crl()})},
    };
    for (const auto& row : rows) {
        EXPECT_TELLING(!readRevocationList(row.bundle).has_value(), row.what);
    }
}

void everyFaultHasItsOwnWords() {
    TEST("every way to fail has words of its own");
    std::set<std::string> texts;
    int faults = 0;
    for (const AuthFault fault :
         {AuthFault::None, AuthFault::Unreadable, AuthFault::DeviceError, AuthFault::LinkDates,
          AuthFault::LinkLifetime, AuthFault::Nonce, AuthFault::Scheme, AuthFault::UnknownRoot,
          AuthFault::BadChain, AuthFault::OutOfDate, AuthFault::NoDevice, AuthFault::Revoked,
          AuthFault::SoundOnly, AuthFault::Signature}) {
        const std::string text = authFaultText(fault);
        EXPECT(!text.empty() && text.back() != '.');
        texts.insert(text);
        faults++;
    }
    EXPECT_EQ(texts.size(), static_cast<size_t>(faults));
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_auth_messages", [] {
        theChallengeHasExactlyTheseBytes();
        anAnswerIsReadInFull();
        whatAnAnswerLeavesOutHasItsDefault();
        theSchemesADeviceMayUse();
        aDeviceThatCannotSaysSo();
        whatIsNoAnswerIsUnreadable();
        theLinksCertificateIsYoung();
        anOldDeviceIsGivenTime();
        aChainThatIsTooOldGetsNone();
        aRevocationListIsReadInFull();
        theFirstListThisPcKnowsIsTheOne();
        aDamagedListIsNone();
        everyFaultHasItsOwnWords();
    });
}
