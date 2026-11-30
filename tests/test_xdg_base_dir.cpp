// SPDX-License-Identifier: LGPL-3.0-or-later

#include "../src/core/xdg_base_dir.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::xdgBaseDir;

static constexpr const char* FALLBACK = "/home/u/.config";

static void testAbsoluteValueIsTheBase() {
    TEST("xdgBaseDir: an absolute value is the base directory");
    EXPECT_EQ(xdgBaseDir("/srv/cfg", FALLBACK), std::string("/srv/cfg"));
    EXPECT_EQ(xdgBaseDir("/", FALLBACK), std::string("/"));
}

static void testUnsetOrEmptyFallsBack() {
    TEST("xdgBaseDir: unset falls back to the default");
    EXPECT_EQ(xdgBaseDir(nullptr, FALLBACK), std::string(FALLBACK));
    TEST("xdgBaseDir: empty falls back to the default");
    EXPECT_EQ(xdgBaseDir("", FALLBACK), std::string(FALLBACK));
}

static void testRelativeValueIsIgnored() {
    TEST("xdgBaseDir: a relative value is invalid and ignored");
    EXPECT_EQ(xdgBaseDir("cfg", FALLBACK), std::string(FALLBACK));
    EXPECT_EQ(xdgBaseDir("./cfg", FALLBACK), std::string(FALLBACK));
    EXPECT_EQ(xdgBaseDir("../cfg", FALLBACK), std::string(FALLBACK));
    EXPECT_EQ(xdgBaseDir("~/cfg", FALLBACK), std::string(FALLBACK));
}

int main() {
    return satellite::test::runMain("test_xdg_base_dir", [] {
        std::cout << "Running XDG base directory tests...\n\n";
        testAbsoluteValueIsTheBase();
        testUnsetOrEmptyFallsBack();
        testRelativeValueIsIgnored();
    });
}
