// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../src/net/origin_guard.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::isLoopbackHost;
using satellite::isLoopbackOrigin;

static void test_host_accepts_loopback() {
    TEST("isLoopbackHost: accepts loopback hosts");
    EXPECT(isLoopbackHost("127.0.0.1"));
    EXPECT(isLoopbackHost("localhost"));
    EXPECT(isLoopbackHost("::1"));
    EXPECT(isLoopbackHost("127.0.0.1:9877"));
    EXPECT(isLoopbackHost("localhost:80"));
    EXPECT(isLoopbackHost("[::1]:9877"));
    EXPECT(isLoopbackHost("[::1]"));
}

static void test_host_rejects_nonloopback() {
    TEST("isLoopbackHost: rejects non-loopback hosts");
    EXPECT(!isLoopbackHost("evil.com"));
    EXPECT(!isLoopbackHost("127.0.0.1.evil.com"));
    EXPECT(!isLoopbackHost("localhost.evil.com"));
    EXPECT(!isLoopbackHost("192.168.1.5"));
    EXPECT(!isLoopbackHost("10.0.0.1"));
    EXPECT(!isLoopbackHost("0.0.0.0"));
    EXPECT(!isLoopbackHost("169.254.169.254"));
    EXPECT(!isLoopbackHost(""));
    EXPECT(!isLoopbackHost("notlocalhost"));
    EXPECT(!isLoopbackHost("127.0.0.1@evil.com"));
    EXPECT(!isLoopbackHost("evil.com:127.0.0.1"));
    EXPECT(!isLoopbackHost(" 127.0.0.1"));
    EXPECT(!isLoopbackHost(" localhost"));
    EXPECT(!isLoopbackHost("127.0.0.1.evil.com:9877"));
    EXPECT(!isLoopbackHost("[::1].evil.com"));
    EXPECT(!isLoopbackHost("[fe80::1]"));
    EXPECT(!isLoopbackHost("[evil.com]"));
    EXPECT(!isLoopbackHost("[::1"));
    EXPECT(!isLoopbackHost("LOCALHOST"));
    EXPECT(!isLoopbackHost("127.0.0.2"));
    EXPECT(!isLoopbackHost("::2"));
    EXPECT(!isLoopbackHost("[::1]extra"));
    EXPECT(!isLoopbackHost("[::1]@evil.com"));
    EXPECT(!isLoopbackHost("evil.com:"));
    EXPECT(!isLoopbackHost("::1:9877"));
    EXPECT(!isLoopbackHost("localhost:80@evil.com"));
    EXPECT(!isLoopbackHost("127.0.0.1:abc"));
    EXPECT(!isLoopbackHost("[::1]:abc"));
    EXPECT(!isLoopbackHost("localhost:0"));
    EXPECT(!isLoopbackHost("localhost:99999"));
    EXPECT(!isLoopbackHost("localhost:"));
    EXPECT(!isLoopbackHost("localhost:80/evil"));
}

static void test_origin_accepts_loopback() {
    TEST("isLoopbackOrigin: accepts loopback origins");
    EXPECT(isLoopbackOrigin("http://127.0.0.1:8080"));
    EXPECT(isLoopbackOrigin("https://localhost"));
    EXPECT(isLoopbackOrigin("http://[::1]:8080"));
}

static void test_origin_rejects_nonloopback() {
    TEST("isLoopbackOrigin: rejects non-loopback / malformed origins");
    EXPECT(!isLoopbackOrigin("http://evil.com"));
    EXPECT(!isLoopbackOrigin("http://127.0.0.1.evil.com"));
    EXPECT(!isLoopbackOrigin("null"));
    EXPECT(!isLoopbackOrigin(""));
    EXPECT(!isLoopbackOrigin("127.0.0.1"));
    EXPECT(!isLoopbackOrigin("http:127.0.0.1"));
    EXPECT(!isLoopbackOrigin("http://localhost.evil.com"));
    EXPECT(!isLoopbackOrigin("https://192.168.1.5"));
    EXPECT(!isLoopbackOrigin("javascript://localhost:1"));
    EXPECT(!isLoopbackOrigin("http://localhost:80/evil"));
    EXPECT(!isLoopbackOrigin("http://localhost:80@evil.com"));
}

int main() {
    return satellite::test::runMain("test_origin_guard", [] {
        std::cout << "Running origin guard tests...\n\n";
        test_host_accepts_loopback();
        test_host_rejects_nonloopback();
        test_origin_accepts_loopback();
        test_origin_rejects_nonloopback();
    });
}
