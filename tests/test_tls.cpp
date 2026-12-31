// SPDX-License-Identifier: LGPL-3.0-or-later
// net/tls.cpp: the certificate and the key that the client API serves with, beside the settings.
#include "core/file_util.h"
#include "net/openssl_handles.h"
#include "net/tls.h"
#include "settings_folder.h"
#include "test_util.h"

#include <openssl/pem.h>

#include <filesystem>
#include <fstream>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {

namespace fs = std::filesystem;
using satellite::test::keepSettingsIn;
using satellite::test::newSettingsFolder;

struct Pair {
    std::string cert;
    std::string key;
    bool isMade = ensureServerCert(cert, key);
};

// As the server does it: OpenSSL opens both by the names it is given.
bool canServe(const Pair& pair) {
    using namespace satellite::net;
    const SslContextHandle context(SSL_CTX_new(TLS_server_method()));
    return SSL_CTX_use_certificate_file(context.get(), pair.cert.c_str(), SSL_FILETYPE_PEM) == 1 &&
           SSL_CTX_use_PrivateKey_file(context.get(), pair.key.c_str(), SSL_FILETYPE_PEM) == 1 &&
           SSL_CTX_check_private_key(context.get()) == 1;
}

void testPairOfTheFirstStart() {
    const fs::path folder = newSettingsFolder();
    TEST("there is no fingerprint before there is a certificate");
    EXPECT_EQ(serverCertSha256Hex(), std::string());

    TEST("the first start makes a pair beside the settings, and OpenSSL can serve with it");
    const Pair first;
    EXPECT(first.isMade);
    EXPECT(fs::is_regular_file(folder / "server-cert.pem"));
    EXPECT(fs::is_regular_file(folder / "server-key.pem"));
    EXPECT_EQ(first.cert, satellite::utf8FromPath(folder / "server-cert.pem"));
    EXPECT_EQ(first.key, satellite::utf8FromPath(folder / "server-key.pem"));
    EXPECT(canServe(first));
    const std::string fingerprint = serverCertSha256Hex();
    EXPECT_EQ(fingerprint.size(), size_t{64});

    TEST("the next start finds that pair instead of making another");
    EXPECT(Pair{}.isMade);
    EXPECT_EQ(serverCertSha256Hex(), fingerprint);

#ifndef _WIN32
    TEST("the key is its owner's alone, and everybody may read the certificate");
    const auto modeOf = [](const fs::path& path) {
        struct stat st{};
        return stat(path.c_str(), &st) == 0 ? st.st_mode & 0777U : 0U;
    };
    EXPECT_EQ(modeOf(folder / "server-key.pem"), mode_t{0600});
    EXPECT_EQ(modeOf(folder / "server-cert.pem"), mode_t{0644});

    TEST("a link in the certificate's place is not followed for the fingerprint");
    fs::rename(folder / "server-cert.pem", folder / "elsewhere.pem");
    fs::create_symlink(folder / "elsewhere.pem", folder / "server-cert.pem");
    EXPECT_EQ(serverCertSha256Hex(), std::string());
#endif
}

void cutInHalf(const fs::path& file) { fs::resize_file(file, fs::file_size(file) / 2); }

void takeAnothersKey(const fs::path& folder) {
    const fs::path other = newSettingsFolder();
    EXPECT(Pair{}.isMade);
    fs::copy_file(other / "server-key.pem", folder / "server-key.pem",
                  fs::copy_options::overwrite_existing);
    keepSettingsIn(folder);
}

void testPairThatCannotBeUsed() {
    struct Damage {
        const char* what;
        void (*happensTo)(const fs::path& folder);
    };
    const Damage damages[] = {
        {"the key is gone", [](const fs::path& in) { fs::remove(in / "server-key.pem"); }},
        {"the certificate is gone", [](const fs::path& in) { fs::remove(in / "server-cert.pem"); }},
        {"the certificate is cut short",
         [](const fs::path& in) { cutInHalf(in / "server-cert.pem"); }},
        {"the key is cut short", [](const fs::path& in) { cutInHalf(in / "server-key.pem"); }},
        {"the key is empty", [](const fs::path& in) { fs::resize_file(in / "server-key.pem", 0); }},
        {"the key is another certificate's", &takeAnothersKey},
    };
    for (const Damage& damage : damages) {
        const fs::path folder = newSettingsFolder();
        EXPECT(Pair{}.isMade);
        const std::string before = serverCertSha256Hex();

        TEST(std::string("the next start makes a new pair where ") + damage.what);
        damage.happensTo(folder);
        const Pair next;
        EXPECT(next.isMade);
        EXPECT(canServe(next));
        const std::string after = serverCertSha256Hex();
        EXPECT(after.size() == 64 && after != before);
    }
}

void testNowhereToPutIt() {
    TEST("where nothing can be written there is no pair, and nobody is told of one");
    const fs::path folder = newSettingsFolder();
    std::ofstream(folder / "file") << "no folder";
    keepSettingsIn(folder / "file" / "settings");
    EXPECT(!Pair{}.isMade);
    EXPECT_EQ(serverCertSha256Hex(), std::string());
}

} // namespace

int main() {
    return satellite::test::runMain("test_tls", []() -> int {
        testPairOfTheFirstStart();
        testPairThatCannotBeUsed();
        testNowhereToPutIt();
        return 0;
    });
}
