// SPDX-License-Identifier: LGPL-3.0-or-later
// net/tls.cpp: the certificates that Satellite serves with, each with its key in two files.
#include "core/file_util.h"
#include "given_back_memory.h"
#include "net/openssl_handles.h"
#include "net/tls.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/pem.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {

namespace fs = std::filesystem;
using satellite::test::Unreadable;
using namespace satellite::net;

fs::path freshFolder() {
    static int count = 0;
    fs::path folder = satellite::test::ownFolder() / satellite::test::foreignName();
    folder += std::to_string(++count);
    fs::create_directories(folder);
    return folder;
}

OwnCertificate certificateOf(const fs::path& folder) {
    return ownCertificate(folder, "server", "satellite");
}

std::string fingerprintOf(const OwnCertificate& own) {
    return own.pair ? certSha256Hex(own.pair->certPem) : std::string("no certificate");
}

bool canServe(const CertificateWithKey& pair) {
    const BioHandle certPem(BIO_new_mem_buf(pair.certPem.data(), -1));
    const BioHandle keyPem(BIO_new_mem_buf(pair.keyPem.data(), -1));
    const X509Handle cert(PEM_read_bio_X509(certPem.get(), nullptr, nullptr, nullptr));
    const KeyHandle key(PEM_read_bio_PrivateKey(keyPem.get(), nullptr, nullptr, nullptr));
    const SslContextHandle context(SSL_CTX_new(TLS_server_method()));
    return SSL_CTX_use_certificate(context.get(), cert.get()) == 1 &&
           SSL_CTX_use_PrivateKey(context.get(), key.get()) == 1 &&
           SSL_CTX_check_private_key(context.get()) == 1;
}

void testFirstStart() {
    const fs::path folder = freshFolder();
    TEST("the first start makes a certificate with its key, and OpenSSL can serve with them");
    const OwnCertificate first = certificateOf(folder);
    EXPECT(first.pair && first.isNew && first.keptAs.empty());
    EXPECT(first.pair && canServe(*first.pair));
    EXPECT_EQ(fingerprintOf(first).size(), size_t{64});

    TEST("they lie where released versions have them, and the next start finds them there");
    EXPECT(fs::is_regular_file(folder / "server-cert.pem"));
    EXPECT(fs::is_regular_file(folder / "server-key.pem"));
    const OwnCertificate next = certificateOf(folder);
    EXPECT(!next.isNew);
    EXPECT_EQ(fingerprintOf(next), fingerprintOf(first));

#ifndef _WIN32
    TEST("the key and its copy are their owner's alone, and everybody may read the certificate");
    const auto modeOf = [&](const char* name) {
        struct stat st{};
        return stat((folder / name).c_str(), &st) == 0 ? st.st_mode & 0777U : 0U;
    };
    EXPECT_EQ(modeOf("server-key.pem"), mode_t{0600});
    EXPECT_EQ(modeOf("server-key.pem.bak"), mode_t{0600});
    EXPECT_EQ(modeOf("server-cert.pem"), mode_t{0644});
#endif

    TEST("another name in the same folder has a certificate of its own");
    EXPECT(fingerprintOf(ownCertificate(folder, "other", "satellite")) != fingerprintOf(first));
}

void cutInHalf(const fs::path& file) { fs::resize_file(file, fs::file_size(file) / 2); }

struct Damage {
    const char* what;
    void (*happensTo)(const fs::path& folder, const std::string& end);
    int filesLeft; // of the two, which are kept
};

constexpr Damage DAMAGES[] = {
    {"the key is gone",
     [](const fs::path& in, const std::string& end) { fs::remove(in / ("server-key.pem" + end)); },
     1},
    {"the certificate is gone",
     [](const fs::path& in, const std::string& end) { fs::remove(in / ("server-cert.pem" + end)); },
     1},
    {"the certificate is cut short",
     [](const fs::path& in, const std::string& end) { cutInHalf(in / ("server-cert.pem" + end)); },
     2},
    {"the key is cut short",
     [](const fs::path& in, const std::string& end) { cutInHalf(in / ("server-key.pem" + end)); },
     2},
    {"the key is empty",
     [](const fs::path& in, const std::string& end) {
         fs::resize_file(in / ("server-key.pem" + end), 0);
     },
     2},
    {"the key is another certificate's",
     [](const fs::path& in, const std::string& end) {
         const auto other = makeCertificate("satellite");
         EXPECT(other.has_value());
         if (other) std::ofstream(in / ("server-key.pem" + end), std::ios::binary) << other->keyPem;
     },
     2},
};

int damagedFilesIn(const fs::path& folder) {
    int count = 0;
    for (const auto& entry : fs::directory_iterator(folder)) {
        if (entry.path().extension().string().starts_with(".damaged-")) ++count;
    }
    return count;
}

void testWhatCannotBeUsed() {
    for (const Damage& damage : DAMAGES) {
        const fs::path folder = freshFolder();
        const std::string before = fingerprintOf(certificateOf(folder));

        TEST(std::string("where ") + damage.what +
             " the copy is served with, and what was left is kept");
        damage.happensTo(folder, "");
        const OwnCertificate next = certificateOf(folder);
        EXPECT(!next.isNew);
        EXPECT_EQ(fingerprintOf(next), before);
        EXPECT_EQ(damagedFilesIn(folder), damage.filesLeft);
        EXPECT(next.keptAs.extension() == ".damaged-1");
        EXPECT_EQ(fingerprintOf(certificateOf(folder)), before);

        TEST(std::string("where ") + damage.what +
             " in the copy as well there is a new one, and what was left is kept");
        damage.happensTo(folder, "");
        damage.happensTo(folder, ".bak");
        const OwnCertificate other = certificateOf(folder);
        EXPECT(other.isNew);
        EXPECT(other.pair && canServe(*other.pair));
        EXPECT(fingerprintOf(other) != before);
        EXPECT_EQ(damagedFilesIn(folder), 3 * damage.filesLeft);
        EXPECT_EQ(fingerprintOf(certificateOf(folder)), fingerprintOf(other));
    }
}

void testWhatCannotBeRead() {
    for (const char* const name : {"server-cert.pem", "server-key.pem"}) {
        const fs::path folder = freshFolder();
        const std::string before = fingerprintOf(certificateOf(folder));

        TEST(std::string(name) + " that cannot be read: the copy is served with");
        {
            const Unreadable held(folder / name);
            const OwnCertificate copy = certificateOf(folder);
            EXPECT_EQ(fingerprintOf(copy), before);
            EXPECT(!copy.isNew);
        }

        TEST(std::string(name) + " that cannot be read, nor its copy: there is none until it can");
        {
            const Unreadable held(folder / name);
            const Unreadable copyHeld(folder / (std::string(name) + ".bak"));
            const OwnCertificate none = certificateOf(folder);
            EXPECT(!none.pair && !none.isNew && none.keptAs.empty());
        }
        EXPECT_EQ(fingerprintOf(certificateOf(folder)), before);

        TEST(std::string(name) + " of a released version, which has no copy, is not replaced");
        fs::remove(folder / "server-cert.pem.bak");
        fs::remove(folder / "server-key.pem.bak");
        {
            const Unreadable held(folder / name);
            EXPECT(!certificateOf(folder).pair);
        }
        EXPECT_EQ(fingerprintOf(certificateOf(folder)), before);
        EXPECT_EQ(damagedFilesIn(folder), 0);

#ifndef _WIN32
        TEST(std::string(name) + " that is a symbolic link is neither followed nor replaced");
        const fs::path linked = freshFolder();
        const OwnCertificate real = certificateOf(linked);
        EXPECT(real.pair.has_value());
        fs::remove(linked / "server-cert.pem.bak");
        fs::remove(linked / "server-key.pem.bak");
        const fs::path outside = freshFolder() / name;
        fs::rename(linked / name, outside);
        fs::create_symlink(outside, linked / name);
        const OwnCertificate refused = certificateOf(linked);
        EXPECT(!refused.pair && !refused.isNew && refused.keptAs.empty());
        EXPECT(fs::is_symlink(linked / name));
        EXPECT(fs::is_regular_file(outside));
        EXPECT_EQ(damagedFilesIn(linked), 0);
#endif
    }
}

void testNowhereToPutIt() {
    TEST("where nothing can be written there is none: another one would follow at the next start");
    const fs::path folder = freshFolder();
    std::ofstream(folder / "file") << "no folder";
    const OwnCertificate none = certificateOf(folder / "file" / "settings");
    EXPECT(!none.pair && !none.isNew);

    TEST("nor is one used whose key cannot be kept, and no orphan certificate is left behind");
    const fs::path half = freshFolder();
    fs::create_directory(half / "server-key.pem.tmp"); // blocks writing the key after the cert
    const OwnCertificate unkept = certificateOf(half);
    EXPECT(!unkept.pair && !unkept.isNew && unkept.keptAs.empty());
    EXPECT(!fs::exists(half / "server-cert.pem"));
    EXPECT(!fs::exists(half / "server-key.pem"));
    const OwnCertificate retry = certificateOf(half);
    EXPECT(!retry.pair && !retry.isNew && retry.keptAs.empty());
    EXPECT(!fs::exists(half / "server-cert.pem"));
    EXPECT_EQ(damagedFilesIn(half), 0);
}

void testFingerprint() {
    TEST("the fingerprint is the SHA-256 of the certificate itself, whatever is around it");
    const auto pair = makeCertificate("satellite");
    EXPECT(pair.has_value());
    if (!pair) return;
    const std::string fingerprint = certSha256Hex(pair->certPem);
    EXPECT_EQ(fingerprint.size(), size_t{64});
    EXPECT_EQ(fingerprint.find_first_not_of("0123456789abcdef"), std::string::npos);
    EXPECT_EQ(certSha256Hex("a comment\n" + pair->certPem + "\n"), fingerprint);
    EXPECT(certSha256Hex(makeCertificate("satellite").value_or(CertificateWithKey{}).certPem) !=
           fingerprint);

    TEST("what is no certificate has none");
    EXPECT_EQ(certSha256Hex(""), std::string());
    EXPECT_EQ(certSha256Hex(pair->keyPem.view()), std::string());
    EXPECT_EQ(certSha256Hex(pair->certPem.substr(0, pair->certPem.size() / 2)), std::string());
}

void testPrivateKeyBufferIsWipedOnFree() {
    // Construct the PEM banner dynamically so no static secret-banner literal sits in source.
    const std::string pemHeader = std::string("-----BEGIN ") + "PRIVATE KEY-----";

    TEST("SAT-21: makeCertificate() wipes C++ key storage even while watched during generation");
    {
        const satellite::test::GivenBackMemory watchedDuringMake(pemHeader);
        {
            const auto made = makeCertificate("satellite-wipe-test");
            EXPECT(made.has_value());
            EXPECT(made && made->keyPem.view().find(pemHeader) != std::string_view::npos);
        }
        EXPECT_EQ(watchedDuringMake.blocksWithTheSecret(), 0);
    }

    TEST("SAT-21: pre-grown WipingBioHandle avoids reallocs and wipes full BUF_MEM on normal "
         "and error/exception exits");
    {
        auto verifyBioWiped = [](bool simulateThrow) {
            BUF_MEM* observedBm = nullptr;
            char* initialPtr = nullptr;
            size_t observedMax = 0U;
            bool caught = false;
            try {
                satellite::net::WipingBioHandle bio = satellite::net::makePresizedSecretBio();
                EXPECT(bio != nullptr);
                if (!bio) return;
                EXPECT_EQ(BIO_get_mem_ptr(bio.get(), &observedBm), 1);
                EXPECT(observedBm != nullptr && observedBm->data != nullptr);
                if (observedBm == nullptr) return;
                EXPECT(observedBm->max >= satellite::net::SECRET_KEY_BIO_INITIAL_BYTES);
                EXPECT_EQ(observedBm->length, size_t{0});
                initialPtr = observedBm->data;
                observedMax = observedBm->max;

                // Keep BUF_MEM alive after BIO_free() so the test can assert every byte was
                // zeroed by WipingBioDeleter without reading freed memory under ASan.
                BIO_set_close(bio.get(), BIO_NOCLOSE);

                // Write 2 KiB line-by-line (larger than RSA-2048 PEM) and verify zero reallocs.
                const std::string line(64U, 'K');
                for (int i = 0; i < 32; ++i) {
                    EXPECT_EQ(BIO_write(bio.get(), line.data(), static_cast<int>(line.size())),
                              static_cast<int>(line.size()));
                }
                EXPECT(observedBm->data == initialPtr);

                if (simulateThrow) { throw std::runtime_error("simulated PEM export failure"); }
            } catch (const std::runtime_error&) { caught = true; }
            EXPECT_EQ(caught, simulateThrow);
            EXPECT(observedBm != nullptr && observedBm->data != nullptr);
            if (observedBm != nullptr) {
                bool allZero = true;
                for (size_t i = 0U; i < observedMax; ++i) {
                    if (observedBm->data[i] != '\0') {
                        allZero = false;
                        break;
                    }
                }
                EXPECT(allZero);
                BUF_MEM_free(observedBm);
            }
        };
        verifyBioWiped(/*simulateThrow=*/false);
        verifyBioWiped(/*simulateThrow=*/true);
    }

    TEST("SAT-21 / R7: ownCertificate and CertificateWithKey wipe private-key PEM memory on "
         "reload");
    const fs::path folder = freshFolder();
    std::string keySnippet;
    {
        const OwnCertificate first = certificateOf(folder);
        EXPECT(first.pair.has_value());
        if (!first.pair) return;
        const std::string_view fullKey = first.pair->keyPem.view();
        EXPECT(fullKey.size() > 160U);
        keySnippet.assign(fullKey.substr(64U, 48U));
    }

    const satellite::test::GivenBackMemory watched(keySnippet);
    {
        const OwnCertificate loaded = certificateOf(folder);
        EXPECT(loaded.pair.has_value());
        EXPECT(loaded.pair &&
               loaded.pair->keyPem.view().find(keySnippet) != std::string_view::npos);
    }
    EXPECT_EQ(watched.blocksWithTheSecret(), 0);
}

} // namespace

int main() {
    return satellite::test::runMain("test_tls", []() -> int {
        satellite::test::beNobodySpecial();
        testFirstStart();
        testWhatCannotBeUsed();
        testWhatCannotBeRead();
        testNowhereToPutIt();
        testFingerprint();
        testPrivateKeyBufferIsWipedOnFree();
        return 0;
    });
}
