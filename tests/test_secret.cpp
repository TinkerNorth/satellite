// SPDX-License-Identifier: LGPL-3.0-or-later
// Unit tests for core/secret.h: SecretText, SecretBytes, SecretArray<N>,
// hexEncodeSecret, and constantTimeEqual. Verifies that destruction, clear,
// overwrite, shrink, move, and buffer reallocation wipe memory cleanly with
// zero secret bytes left in freed heap or stack storage (safe under ASan/UBSan/TSan).
#include "core/secret.h"
#include "given_back_memory.h"
#include "test_util.h"

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using satellite::constantTimeEqual;
using satellite::hexEncodeSecret;
using satellite::SecretArray;
using satellite::SecretBytes;
using satellite::SecretText;
using satellite::test::GivenBackMemory;

namespace {

// Deterministic synthetic canary generated at runtime so test fixtures carry
// distinct byte patterns without embedding hardcoded hex/key string literals.
std::string makeCanary(size_t len, size_t seed) {
    static constexpr std::string_view kAlphabet = "0123456789abcdef";
    std::string out;
    out.reserve(len);
    for (size_t i = 0U; i < len; ++i) {
        out.push_back(kAlphabet[(seed + i * 7U) % kAlphabet.size()]);
    }
    return out;
}

void testSecretTextLifecycleAndWiping() {
    TEST("SecretText: destruction wipes heap storage (including short PIN-length strings)");
    {
        // 4-char PIN (would sit inside std::string SSO on every standard library).
        const std::string canary = "9482";
        auto secret = std::make_unique<SecretText>(canary);
        EXPECT_EQ(secret->size(), size_t{4});
        EXPECT_EQ(secret->view(), std::string_view(canary));
        const GivenBackMemory watched(canary);
        secret.reset();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    TEST("SecretText: long fixture destruction wipes every freed byte");
    {
        const std::string fixture = makeCanary(64U, 1U);
        auto secret = std::make_unique<SecretText>(fixture);
        const GivenBackMemory watched(fixture);
        secret.reset();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    TEST("SecretText: reallocation while growing wipes the previous buffer before freeing it");
    {
        const std::string first = makeCanary(40U, 3U);
        const std::string chunk = makeCanary(32U, 9U);
        SecretText s(first);
        const GivenBackMemory watched(first);
        // Force multiple growths well past initial capacity.
        for (int i = 0; i < 16; ++i) { s.append(chunk); }
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
        s.clear();
        EXPECT(s.empty());
        EXPECT_EQ(s.size(), size_t{0});
        EXPECT_EQ(std::string_view(s.c_str()), std::string_view{});
    }

    TEST("SecretText: overwrite with shorter secret wipes trailing bytes and clears cleanly");
    {
        const std::string longer = makeCanary(52U, 5U);
        SecretText s(longer);
        const GivenBackMemory watched(longer);
        s = "short";
        EXPECT_EQ(s.view(), std::string_view("short"));
        // Verify tail bytes beyond "short" are zeroed in place.
        const char* raw = s.data();
        for (size_t i = 5U; i < s.capacity(); ++i) { EXPECT_EQ(raw[i], '\0'); }
        s.clear();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    TEST("SecretText: move transfers ownership without copying or leaving bytes in source");
    {
        const std::string fixture = makeCanary(52U, 7U);
        SecretText src(fixture);
        const SecretText* const srcView = &src;
        const char* originalPtr = src.data();
        SecretText dst(std::move(src));
        EXPECT(srcView->empty());
        EXPECT_EQ(srcView->c_str()[0], '\0');
        EXPECT(dst.data() == originalPtr);
        EXPECT_EQ(dst.view(), std::string_view(fixture));

        // Move-assign over an existing secret wipes the overwritten destination.
        const std::string doomed = makeCanary(48U, 11U);
        SecretText target(doomed);
        const GivenBackMemory watchedDoomed(doomed);
        const SecretText* const dstView = &dst;
        target = std::move(dst);
        EXPECT(dstView->empty());
        EXPECT_EQ(watchedDoomed.blocksWithTheSecret(), 0);
        EXPECT_EQ(target.view(), std::string_view(fixture));
    }

    TEST("SecretText::takeAndWipe wipes the caller's std::string buffer");
    {
        const std::string expected = makeCanary(44U, 13U);
        const GivenBackMemory watched(expected);
        SecretText taken;
        {
            std::string raw = expected;
            taken = SecretText::takeAndWipe(raw);
            EXPECT(raw.empty());
        }
        EXPECT_EQ(taken.view(), std::string_view(expected));
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }
}

void testSecretBytesLifecycleAndWiping() {
    TEST("SecretBytes: growth reallocation, shrink, overwrite, move, and destruction wipe memory");
    const std::string needle = makeCanary(36U, 2U);
    const std::string chunk = makeCanary(30U, 4U);
    const auto asSpan =
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(needle.data()), needle.size());

    {
        SecretBytes buf;
        buf.append(asSpan);
        const GivenBackMemory watched(needle);
        // Trigger multiple reallocations.
        for (int i = 0; i < 8; ++i) { buf.append(chunk); }
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);

        // Shrink wipes tail in place.
        buf.resize(8U);
        EXPECT_EQ(buf.size(), size_t{8});
        buf.clear();
        EXPECT(buf.empty());
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    {
        const GivenBackMemory watched(needle);
        SecretBytes owned;
        {
            std::vector<uint8_t> raw(asSpan.begin(), asSpan.end());
            owned = SecretBytes::takeAndWipe(raw);
            EXPECT(raw.empty());
        }
        EXPECT_EQ(owned.size(), needle.size());
        owned.clear();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }
}

void testSecretArrayMoveAndDestruction() {
    TEST("SecretArray<N>: move-construct and move-assign wipe moved-from source in place");
    std::array<uint8_t, 16> raw{};
    for (size_t i = 0U; i < raw.size(); ++i) { raw[i] = static_cast<uint8_t>(0xA1U + i); }

    SecretArray<16> a(raw);
    const uint8_t* const aStorage = a.data();
    EXPECT(a == raw);
    SecretArray<16> b(std::move(a));
    EXPECT(b == raw);
    for (size_t i = 0U; i < SecretArray<16>::size(); ++i) { EXPECT_EQ(aStorage[i], uint8_t{0}); }

    SecretArray<16> c;
    const uint8_t* const bStorage = b.data();
    c = std::move(b);
    EXPECT(c == raw);
    for (size_t i = 0U; i < SecretArray<16>::size(); ++i) { EXPECT_EQ(bStorage[i], uint8_t{0}); }

    TEST("SecretArray<N>: heap destruction wipes its storage before operator delete");
    {
        const std::string_view needle(reinterpret_cast<const char*>(raw.data()), raw.size());
        auto boxed = std::make_unique<SecretArray<16>>(raw);
        const GivenBackMemory watched(needle);
        boxed.reset();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }
}

void testHexEncodeSecretAndConstantTimeEqual() {
    TEST("hexEncodeSecret encodes directly into SecretText without leaking intermediate buffers");
    const std::array<uint8_t, 16> sample = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                            0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    const std::string expectedHex = "000102030405060708090a0b0c0d0e0f";
    const GivenBackMemory watched(expectedHex);
    {
        const SecretText hex = hexEncodeSecret(sample);
        EXPECT_EQ(hex.view(), std::string_view(expectedHex));
        EXPECT(constantTimeEqual(hex.view(), expectedHex));
        EXPECT(!constantTimeEqual(hex.view(), "000102030405060708090a0b0c0d0e0e"));
        EXPECT(!constantTimeEqual(hex.view(), "00010203"));
    }
    EXPECT_EQ(watched.blocksWithTheSecret(), 0);
}

void testSelfAppendAliasingAndOverflowGuards() {
    TEST("SecretText: self-append and subview-append across reallocations wipe old buffers "
         "without UAF");
    {
        const std::string seed = makeCanary(24U, 6U);
        // Pre-compute expected strings before arming GivenBackMemory so std::string's
        // own growth reallocations do not count as secret leaks.
        std::string expectedDoubled = seed;
        for (int i = 0; i < 4; ++i) { expectedDoubled.append(expectedDoubled); }
        std::string expectedWithSub = expectedDoubled + expectedDoubled.substr(5U, 20U);
        const std::string expectedAssigned = expectedWithSub.substr(3U, 18U);

        SecretText s(seed);
        const GivenBackMemory watched(seed);
        for (int i = 0; i < 4; ++i) { s.append(s.view()); }
        EXPECT_EQ(s.view(), std::string_view(expectedDoubled));

        s.append(s.view().substr(5U, 20U));
        EXPECT_EQ(s.view(), std::string_view(expectedWithSub));

        s = s.view().substr(3U, 18U);
        EXPECT_EQ(s.view(), std::string_view(expectedAssigned));

        s.clear();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    TEST("SecretBytes: self-append and subspan-append across reallocations wipe old buffers "
         "without UAF");
    {
        const std::string seed = makeCanary(24U, 8U);
        std::string expectedDoubled = seed;
        for (int i = 0; i < 4; ++i) { expectedDoubled.append(expectedDoubled); }
        const std::string expectedWithSub = expectedDoubled + expectedDoubled.substr(4U, 16U);

        const auto seedSpan =
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(seed.data()), seed.size());
        SecretBytes b(seedSpan);
        const GivenBackMemory watched(seed);
        for (int i = 0; i < 4; ++i) { b.append(b.span()); }
        EXPECT_EQ(b.size(), expectedDoubled.size());
        EXPECT_EQ(std::memcmp(b.data(), expectedDoubled.data(), expectedDoubled.size()), 0);

        b.append(b.span().subspan(4U, 16U));
        EXPECT_EQ(b.size(), expectedWithSub.size());
        EXPECT_EQ(std::memcmp(b.data(), expectedWithSub.data(), expectedWithSub.size()), 0);

        b.clear();
        EXPECT_EQ(watched.blocksWithTheSecret(), 0);
    }

    TEST("SecretText / SecretBytes / hexEncodeSecret: overflow guards throw std::length_error");
    {
        SecretText s;
        bool threwReserve = false;
        try {
            s.reserve(std::numeric_limits<size_t>::max());
        } catch (const std::length_error&) { threwReserve = true; }
        EXPECT(threwReserve);

        s.assign("abc");
        bool threwAppend = false;
        try {
            s.append(std::string_view(s.data(), std::numeric_limits<size_t>::max() - 1U));
        } catch (const std::length_error&) { threwAppend = true; }
        EXPECT(threwAppend);

        SecretBytes b;
        b.push_back(uint8_t{1});
        bool threwBytesAppend = false;
        try {
            b.append(std::span<const uint8_t>(b.data(), std::numeric_limits<size_t>::max()));
        } catch (const std::length_error&) { threwBytesAppend = true; }
        EXPECT(threwBytesAppend);

        const uint8_t dummy = 0xABU;
        bool threwHex = false;
        try {
            (void)hexEncodeSecret(&dummy, std::numeric_limits<size_t>::max());
        } catch (const std::length_error&) { threwHex = true; }
        EXPECT(threwHex);

        // Zero-length SecretArray<0> compiles and moves/assigns cleanly without UB.
        SecretArray<0> emptyA;
        SecretArray<0> emptyB(std::move(emptyA));
        emptyA = emptyB;
        emptyB.wipe();
        EXPECT(emptyB.empty());
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_secret", [] {
        testSecretTextLifecycleAndWiping();
        testSecretBytesLifecycleAndWiping();
        testSecretArrayMoveAndDestruction();
        testHexEncodeSecretAndConstantTimeEqual();
        testSelfAppendAliasingAndOverflowGuards();
    });
}
