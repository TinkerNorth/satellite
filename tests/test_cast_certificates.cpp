// SPDX-License-Identifier: LGPL-3.0-or-later
// Certificates of devices that were sold, as openscreen publishes them (lib/VENDORED.md),
// up to Google's authorities: what no certificate made in a test can show.
#include "cast_test_chain.h"

#include "net/base64_util.h"
#include "net/cast_certificates.h"
#include "net/cast_device_auth.h"
#include "test_util.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;

namespace {

constexpr int64_t JANUARY_2015 = 1'420'070'400;
constexpr int64_t APRIL_2016 = 1'459'468'800;
constexpr int64_t JANUARY_2027 = 1'798'761'600;
constexpr int64_t MARCH_2037 = 2'119'478'400;
constexpr int64_t FEBRUARY_2052 = 2'592'777'600;

// The device's own certificate, then those above it.
std::vector<Certificate> chainIn(const char* file) {
    std::ifstream in(std::string(CAST_FIXTURES) + "/" + file, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    constexpr std::string_view BEGIN = "-----BEGIN CERTIFICATE-----";
    std::vector<Certificate> out;
    for (size_t at = text.find(BEGIN); at != std::string::npos; at = text.find(BEGIN, at + 1)) {
        out.push_back(read(need(certificateFromPem(std::string_view(text).substr(at)))));
    }
    EXPECT_TELLING(out.size() == 2, file << " has " << out.size() << " certificates");
    return out;
}

struct Sold {
    explicit Sold(const char* file) : between(chainIn(file)) {
        device = std::move(between.front());
        between.erase(between.begin());
    }
    Certificate device;
    std::vector<Certificate> between;
};

void devicesThatWereSoldAreGenuine() {
    TEST("the certificates of devices that were sold hold when Chromium says they do");
    const CastAnchors google = castAnchors();
    const struct {
        const char* file;
        int64_t atS;
        AuthFault expected;
    } rows[] = {
        {"chromecast_gen1.pem", APRIL_2016, AuthFault::None},
        {"chromecast_gen1.pem", JANUARY_2027, AuthFault::None},
        {"chromecast_gen2.pem", JANUARY_2015, AuthFault::OutOfDate},
        {"chromecast_gen2.pem", APRIL_2016, AuthFault::None},
        // The authority above it ended in March 2025, and Google goes on taking it.
        {"chromecast_gen2.pem", JANUARY_2027, AuthFault::None},
        {"chromecast_gen2.pem", MARCH_2037, AuthFault::None},
        {"chromecast_gen2.pem", FEBRUARY_2052, AuthFault::OutOfDate},
        // Made for a year, so nothing is added to it.
        {"vizio.pem", APRIL_2016, AuthFault::None},
        {"vizio.pem", JANUARY_2027, AuthFault::OutOfDate},
    };
    for (const auto& row : rows) {
        const Sold sold(row.file);
        const AuthFault fault =
            findChain(sold.device, CertificateUse::Device, sold.between, google.devices, row.atS)
                .fault;
        EXPECT_TELLING(fault == row.expected,
                       row.file << " at " << row.atS << ": " << authFaultText(fault));
    }
}

void aChainNamesItsWayUp() {
    TEST("a chain runs from the device to the root, and only through what was sent");
    const CastAnchors google = castAnchors();
    const Sold sold("chromecast_gen2.pem");
    const CertificateChain chain =
        findChain(sold.device, CertificateUse::Device, sold.between, google.devices, APRIL_2016);
    EXPECT((chain.links ==
            std::vector<const Certificate*>{&sold.device, &sold.between[0], &google.devices[0]}));
    EXPECT(findChain(sold.device, CertificateUse::Device, {}, google.devices, APRIL_2016).fault ==
           AuthFault::UnknownRoot);
    for (const Certificate* one : chain.links) EXPECT(isForSoundOnly(*one) == false);
}

// openscreen publishes these two, made with the first device's key over the word STRING.
constexpr const char* SIGNED_WITH_SHA1 =
    "Ctq1QFyOU4naZ0coq2QN7Lgf1nUol1/gEVE1KnDY9k3o0C7geXU6Jb9AD23RIOOCvQWHVwEedrf0"
    "17MQSmyK+T3n62LpX3OrbiL1WU3Eo5XDvnsEWjZn7nGy6GC+qiyQNtfwQijUKZ8wqhBPKuFyZ8y1"
    "RHt/iUWfw51q8Hh3bZ8TWDUJjHGvNEsYxwfS8gNI4kB1O+szdI0ztEXiWVaLx05gx+zI0zIWILDH"
    "DRRLaL95rX5HXV21jLbDJ7nYJXDAjRImUeit3vjoPkfQ3xF9NFCoiYlZk4o9iK/VHug0LphiOcEi"
    "Bvc+mP1vOkXQtzrlqjg1LOl4ceLwb2CVwGBfww==";
constexpr const char* SIGNED_WITH_SHA256 =
    "KHPkhPyRNRgMlbl2huwO0N49CRgS820hnooUYJxxb9KGv0Z5Sz+Pw8QeuQa5PGoldmnTx3t10uDs"
    "vlEvWpKDttNv9AzitLbbCeU+eHLjpFJM9A0o/cGkygnq+3uQHgAsyYq3X6gypY+cNRK32otoCGqK"
    "JDcqLbHlBsal+KyusUswaJXpZoZpVX+ism/hUzq2MOETZdtvHorqeYjPMW0/chau4rFXINQRaK20"
    "mXJUgIuyxevMfyPyrw7+71Zxbgr3CP02JC02Ii7wgcT21MCExfmbGTMYePAAWO/9R1dsZPhtpkDC"
    "UN63lA5GI3J9EHkQaw8ld5ogd0gZ1VE/7Nw7rA==";

void aRealDevicesSignatureHolds() {
    TEST("a real device's signature holds over what it signed, and over nothing else");
    const Sold sold("chromecast_gen1.pem");
    const Bytes sha1 = satellite::base64Decode(SIGNED_WITH_SHA1);
    const Bytes sha256 = satellite::base64Decode(SIGNED_WITH_SHA256);
    const Bytes text = bytesOf("STRING");
    EXPECT(signedBy(sold.device, SignatureHash::Sha1, text, sha1));
    EXPECT(signedBy(sold.device, SignatureHash::Sha256, text, sha256));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, text, sha1));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha1, text, sha256));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, bytesOf("STRINg"), sha256));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, {}, sha256));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, text, {}));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, text, Bytes(256, 0)));
    EXPECT(!signedBy(sold.device, SignatureHash::Sha256, text, sha256 + Bytes{0}));
    EXPECT(!signedBy(sold.between[0], SignatureHash::Sha256, text, sha256));
}

void aCertificateIsReadWholeOrNotAtAll() {
    TEST("a certificate is read whole or not at all");
    const Bytes der = Sold("chromecast_gen1.pem").device.der;
    const Certificate whole = read(der);
    EXPECT((whole.dates == Validity{1'405'898'540, 2'036'618'540}));
    EXPECT(whole.signedPart.size() < der.size());
    for (size_t size = 0; size < der.size(); size += 7) {
        const Bytes part(der.begin(), der.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT_TELLING(!readCertificate(part).has_value(), "the first " << size);
    }
    EXPECT(!readCertificate(der + Bytes{0}).has_value());
    EXPECT(!certificateFromPem("").has_value());
    EXPECT(!certificateFromPem("-----BEGIN CERTIFICATE-----\nAAAA\n").has_value());
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_certificates", [] {
        devicesThatWereSoldAreGenuine();
        aChainNamesItsWayUp();
        aRealDevicesSignatureHolds();
        aCertificateIsReadWholeOrNotAtAll();
    });
}
