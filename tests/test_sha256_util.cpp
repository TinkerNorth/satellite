// SPDX-License-Identifier: LGPL-3.0-or-later
// net/sha256_util.h: SHA-256 of bytes, of pieces, and of a downloaded update.
#include "hermetic.h"
#include "net/sha256_util.h"
#include "test_util.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using satellite::net::sha256Hex;

constexpr const char* OF_NOTHING =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

void testBytes() {
    TEST("sha256Hex: the published answers for nothing and for \"abc\" (FIPS 180-2)");
    EXPECT_EQ(sha256Hex(""), std::string(OF_NOTHING));
    EXPECT_EQ(sha256Hex("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    TEST("sha256Chunks: pieces, empty ones among them, hash as the whole does");
    const std::array<std::string_view, 4> pieces = {"a", "", "bc", ""};
    const auto digest = satellite::net::sha256Chunks(pieces);
    EXPECT_EQ(hexEncode(digest.data(), digest.size()), sha256Hex("abc"));
}

void testFile() {
    using satellite::net::sha256OfFile;
    // Letters that a Windows code page lacks, as a person's profile folder may have.
    const std::filesystem::path file =
        satellite::test::ownFolder() / std::filesystem::path(u8"Jos\u00e9-\u65e5\u672c.bin");
    const auto hashOf = [&file](const std::string& content) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << content;
        std::string hex;
        std::string error;
        EXPECT_TELLING(sha256OfFile(file, hex, error), error);
        return hex;
    };
    // It is read in pieces of 64 KiB.
    for (const size_t size : {size_t{0}, size_t{11}, size_t{65'536}, size_t{200'000}}) {
        TEST("sha256OfFile: a file of " + std::to_string(size) + " bytes, whatever its name");
        std::string content(size, '\0');
        for (size_t i = 0; i < size; ++i) content[i] = static_cast<char>(i * 31);
        EXPECT_EQ(hashOf(content), sha256Hex(content));
    }

    TEST("sha256OfFile: a file that is not there has no hash, and says so");
    std::filesystem::remove(file);
    std::string hex;
    std::string error;
    EXPECT(!sha256OfFile(file, hex, error));
    EXPECT_EQ(hex, std::string());
    EXPECT_EQ(error, std::string("Cannot open file for hashing"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_sha256_util", []() -> int {
        testBytes();
        testFile();
        return 0;
    });
}
