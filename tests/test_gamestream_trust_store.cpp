// SPDX-License-Identifier: LGPL-3.0-or-later
// gamestream/gs_trust_store.cpp: GameStream's own certificate and who is paired with it, over real
// files.
#include "core/file_util.h"
#include "core/json.h"
#include "gamestream/gs_trust_store.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;
using satellite::FileTrouble;
using satellite::test::Unreadable;
using namespace satellite::gamestream;

constexpr const char* CERT = "gamestream-server-cert.pem";
constexpr const char* KEY = "gamestream-server-key.pem";
constexpr const char* PAIRINGS = "gamestream_paired.json";

fs::path freshFolder() {
    static int count = 0;
    fs::path folder = satellite::test::ownFolder() / satellite::test::foreignName();
    folder += std::to_string(++count);
    return folder; // which the store makes itself
}

std::string bytesOf(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void put(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

std::string certificate() {
    const auto made = satellite::net::makeCertificate("client");
    EXPECT(made.has_value());
    return made ? made->certPem : std::string();
}

std::string fingerprintOf(const GameStreamTrustStore& store) {
    return satellite::net::certSha256Hex(store.serverIdentity().certPem);
}

std::optional<FileTrouble> troubleOf(const GameStreamTrustStore& store) {
    const auto notice = store.notice();
    return notice ? std::optional(notice->trouble) : std::nullopt;
}

// The store as it was left by the run before, with a TV that owns it and a tablet that may look.
struct Left {
    explicit Left(bool withCopies) {
        GameStreamTrustStore store(folder);
        EXPECT(store.initialize());
        EXPECT(store.addOrUpdateClient("tv", "Living Room TV", certificate()).has_value());
        EXPECT(store.addOrUpdateClient("tablet", "Guest Tablet", certificate()).has_value());
        fingerprint = fingerprintOf(store);
        if (withCopies) return; // released versions make none
        for (const char* name : {CERT, KEY, PAIRINGS}) {
            fs::remove(folder / (std::string(name) + ".bak"));
        }
    }

    bool isAllIn(GameStreamTrustStore& store) const {
        const auto tv = store.findByUuid("tv");
        const auto tablet = store.findByUuid("tablet");
        return fingerprintOf(store) == fingerprint && tv && tv->permissions == PERM_ALL &&
               tv->isPrimary && tablet && tablet->permissions == PERM_VIEW_ONLY;
    }

    const fs::path folder = freshFolder();
    std::string fingerprint;
};

void testAStoreOfItsOwn() {
    const fs::path folder = freshFolder();
    GameStreamTrustStore store(folder);
    TEST("the first start makes a certificate, where released versions have it, and has nobody");
    EXPECT(store.initialize());
    EXPECT(!store.notice());
    EXPECT(fs::is_regular_file(folder / CERT) && fs::is_regular_file(folder / KEY));
    EXPECT_EQ(store.clientCount(), size_t{0});

    TEST("the first to pair may do everything, and everybody after it only look");
    const std::string tvCert = certificate();
    const auto tv = store.addOrUpdateClient("tv", "Living Room TV", tvCert);
    const auto tablet = store.addOrUpdateClient("tablet", "", certificate());
    EXPECT(tv && tv->permissions == PERM_ALL && tv->isPrimary);
    EXPECT(tablet && tablet->permissions == PERM_VIEW_ONLY && !tablet->isPrimary);
    EXPECT(tablet && tablet->name == "Moonlight Client");

    TEST("one that pairs again keeps its place and its permissions, and its name if it has none");
    const auto again = store.addOrUpdateClient("tv-after-a-reset", "", tvCert);
    EXPECT(again && again->uuid == "tv-after-a-reset" && again->name == "Living Room TV" &&
           again->permissions == PERM_ALL && again->isPrimary);
    EXPECT_EQ(store.clientCount(), size_t{2});

    TEST("permissions that were given and clients that were removed are so at the next start too");
    EXPECT(store.setClientPermissions("tablet", PERM_VIEW_ONLY | PERM_CONTROLLER_INPUT));
    EXPECT(store.removeClient("tv-after-a-reset"));
    EXPECT(!store.removeClient("tv-after-a-reset"));
    EXPECT(!store.setClientPermissions("nobody", PERM_ALL));
    GameStreamTrustStore next(folder);
    EXPECT(next.initialize());
    EXPECT_EQ(fingerprintOf(next), fingerprintOf(store));
    EXPECT_EQ(next.clientCount(), size_t{1});
    const auto reloaded = next.findByUuid("tablet");
    EXPECT(reloaded && reloaded->permissions == (PERM_VIEW_ONLY | PERM_CONTROLLER_INPUT));
    EXPECT(reloaded && next.findByFingerprint(reloaded->certFingerprintSha256).has_value());
    EXPECT(reloaded && next.findByCertPem(reloaded->certPem).has_value());

    TEST("what is no certificate, or has no id, does not pair");
    EXPECT(!store.addOrUpdateClient("x", "X", "no certificate"));
    EXPECT(!store.addOrUpdateClient("", "X", certificate()));
}

void testAFileOfAReleasedVersion() {
    TEST("the file of a released version is read, without what is no client in it");
    const fs::path folder = freshFolder();
    fs::create_directories(folder);
    const std::string cert = certificate();
    satellite::JsonOut file;
    file["schemaVersion"] = 1;
    file["isolatedStore"] = "gamestream";
    satellite::JsonOut tv;
    tv["uuid"] = "tv";
    tv["name"] = "TV";
    tv["certPem"] = cert;
    tv["certFingerprintSha256"] = "is worked out again";
    tv["permissions"] = PERM_ALL;
    tv["pairedAtUnixSec"] = 1'700'000'000;
    tv["isPrimary"] = true;
    satellite::JsonOut noCertificate = tv;
    noCertificate["certPem"] = "nothing";
    satellite::JsonOut noId = tv;
    noId["uuid"] = 7;
    file["clients"] = satellite::JsonOut::array({tv, noCertificate, noId, "nobody"});
    put(folder / PAIRINGS, satellite::jsonDumpPretty(file));

    GameStreamTrustStore store(folder);
    EXPECT(store.initialize());
    EXPECT_EQ(store.clientCount(), size_t{1});
    const auto client = store.findByUuid("tv");
    EXPECT(client && client->name == "TV" && client->permissions == PERM_ALL &&
           client->pairedAtUnixSec == 1'700'000'000 && client->isPrimary);
    EXPECT(client && client->certFingerprintSha256 == satellite::net::certSha256Hex(cert));
}

void testWhatCannotBeRead() {
    for (const char* const name : {CERT, KEY, PAIRINGS}) {
        const Left left(/*withCopies=*/false);
        const std::string before = bytesOf(left.folder / name);
        GameStreamTrustStore store(left.folder);

        TEST(std::string(name) + " cannot be read and has no copy: there is no store, and nobody "
                                 "can pair");
        {
            const Unreadable held(left.folder / name);
            EXPECT(!store.initialize());
            EXPECT(troubleOf(store) == FileTrouble::GameStreamUnread);
        }
        EXPECT(bytesOf(left.folder / name) == before);

        TEST(std::string(name) + " can be read again: everybody and the certificate are back");
        EXPECT(store.initialize());
        EXPECT(!store.notice());
        EXPECT(left.isAllIn(store));
        const auto next = store.addOrUpdateClient("new", "New", certificate());
        EXPECT(next && !next->isPrimary && next->permissions == PERM_VIEW_ONLY);
    }
}

void testWhatCannotBeReadButHasACopy() {
    TEST("pairings that cannot be read are had from their copy, and nothing is changed until they "
         "can be");
    const Left left(/*withCopies=*/true);
    GameStreamTrustStore store(left.folder);
    {
        const Unreadable held(left.folder / PAIRINGS);
        EXPECT(store.initialize());
        EXPECT(left.isAllIn(store));
        EXPECT(!store.addOrUpdateClient("new", "New", certificate()));
        EXPECT(!store.removeClient("tv"));
        EXPECT(!store.setClientPermissions("tablet", PERM_ALL));
        EXPECT(left.isAllIn(store));
        EXPECT_EQ(store.clientCount(), size_t{2});
    }
    EXPECT(store.addOrUpdateClient("new", "New", certificate()).has_value());
    EXPECT(store.removeClient("tablet"));
    GameStreamTrustStore next(left.folder);
    EXPECT(next.initialize());
    EXPECT_EQ(next.clientCount(), size_t{2});
    EXPECT(next.findByUuid("tv").has_value() && next.findByUuid("new").has_value());
}

void testSomebodyElsesChange() {
    TEST("what another Satellite has written since is not lost");
    const Left left(/*withCopies=*/true);
    GameStreamTrustStore one(left.folder);
    GameStreamTrustStore other(left.folder);
    EXPECT(one.initialize() && other.initialize());
    EXPECT(other.addOrUpdateClient("theirs", "Theirs", certificate()).has_value());
    EXPECT(!one.addOrUpdateClient("ours", "Ours", certificate())); // it sees that by writing
    EXPECT(one.addOrUpdateClient("ours", "Ours", certificate()).has_value());
    EXPECT(one.findByUuid("theirs").has_value());
    EXPECT_EQ(one.clientCount(), size_t{4});
}

void testDamage() {
    const struct {
        const char* what;
        std::string (*of)(const std::string& whole);
    } damages[] = {
        {"cut short", [](const std::string& whole) { return whole.substr(0, whole.size() / 2); }},
        {"empty", [](const std::string&) { return std::string(); }},
        {"a list at the top", [](const std::string&) { return std::string("[]"); }},
        {"without the clients", [](const std::string&) { return std::string("{}"); }},
    };
    for (const auto& damage : damages) {
        for (const bool withCopy : {true, false}) {
            const Left left(withCopy);
            const std::string broken = damage.of(bytesOf(left.folder / PAIRINGS));
            put(left.folder / PAIRINGS, broken);
            GameStreamTrustStore store(left.folder);

            TEST(std::string("pairings ") + damage.what + (withCopy ? ", with" : ", without") +
                 " a copy: what is damaged is kept");
            EXPECT(store.initialize());
            EXPECT(bytesOf(left.folder / (std::string(PAIRINGS) + ".damaged-1")) == broken);
            EXPECT_EQ(fingerprintOf(store), left.fingerprint);
            if (withCopy) {
                EXPECT(left.isAllIn(store));
                EXPECT(!store.notice());
            } else {
                EXPECT_EQ(store.clientCount(), size_t{0});
                EXPECT(troubleOf(store) == FileTrouble::GameStreamLost);
            }
        }
    }

    TEST("a key that is damaged and has no copy: a new certificate, and whoever is paired has to "
         "hear of it");
    const Left left(/*withCopies=*/false);
    put(left.folder / KEY, "no key");
    GameStreamTrustStore store(left.folder);
    EXPECT(store.initialize());
    EXPECT(fingerprintOf(store) != left.fingerprint);
    EXPECT_EQ(store.clientCount(), size_t{2});
    EXPECT(troubleOf(store) == FileTrouble::GameStreamLost);
    EXPECT_EQ(bytesOf(left.folder / (std::string(KEY) + ".damaged-1")), std::string("no key"));

    TEST("the same where it is gone without a trace: then the folder is what there is to name");
    const Left gone(/*withCopies=*/false);
    fs::remove(gone.folder / CERT);
    fs::remove(gone.folder / KEY);
    GameStreamTrustStore without(gone.folder);
    EXPECT(without.initialize());
    EXPECT(without.notice() == (satellite::FileNotice{FileTrouble::GameStreamLost,
                                                      satellite::utf8FromPath(gone.folder)}));

    TEST("pairings damaged while the key cannot be read: the loss is still told once the key can");
    const Left both(/*withCopies=*/false);
    put(both.folder / PAIRINGS, "broken");
    GameStreamTrustStore retrying(both.folder);
    {
        const Unreadable held(both.folder / KEY);
        EXPECT(!retrying.initialize());
        EXPECT(troubleOf(retrying) == FileTrouble::GameStreamUnread);
    }
    EXPECT(retrying.initialize());
    EXPECT_EQ(retrying.clientCount(), size_t{0});
    EXPECT(retrying.notice() ==
           (satellite::FileNotice{
               FileTrouble::GameStreamLost,
               satellite::utf8FromPath(both.folder / (std::string(PAIRINGS) + ".damaged-1"))}));
}

void testInMemory() {
    TEST("without a folder it is in memory alone");
    GameStreamTrustStore store;
    EXPECT(store.initialize());
    EXPECT(!fingerprintOf(store).empty());
    EXPECT(store.addOrUpdateClient("tv", "TV", certificate()).has_value());
    EXPECT(store.removeClient("tv"));
    EXPECT_EQ(store.clientCount(), size_t{0});
}

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_trust_store", [] {
        satellite::test::beNobodySpecial();
        testAStoreOfItsOwn();
        testAFileOfAReleasedVersion();
        testWhatCannotBeRead();
        testWhatCannotBeReadButHasACopy();
        testSomebodyElsesChange();
        testDamage();
        testInMemory();
    });
}
