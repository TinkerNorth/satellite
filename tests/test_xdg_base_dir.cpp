// SPDX-License-Identifier: LGPL-3.0-or-later

#include "../src/core/xdg_base_dir.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::xdgBaseDir;

static const std::string FALLBACK = "/home/u/.config";

static void testAbsoluteValueIsTheBase() {
    TEST("xdgBaseDir: an absolute value is the base directory");
    EXPECT_EQ(xdgBaseDir("/srv/cfg", FALLBACK), std::string("/srv/cfg"));
    EXPECT_EQ(xdgBaseDir("/", FALLBACK), std::string("/"));
}

static void testUnsetOrEmptyFallsBack() {
    TEST("xdgBaseDir: unset falls back to the default");
    EXPECT_EQ(xdgBaseDir(nullptr, FALLBACK), FALLBACK);
    TEST("xdgBaseDir: empty falls back to the default");
    EXPECT_EQ(xdgBaseDir("", FALLBACK), FALLBACK);
}

static void testRelativeValueIsIgnored() {
    TEST("xdgBaseDir: a relative value is invalid and ignored");
    EXPECT_EQ(xdgBaseDir("cfg", FALLBACK), FALLBACK);
    EXPECT_EQ(xdgBaseDir("./cfg", FALLBACK), FALLBACK);
    EXPECT_EQ(xdgBaseDir("../cfg", FALLBACK), FALLBACK);
    EXPECT_EQ(xdgBaseDir("~/cfg", FALLBACK), FALLBACK);
}

int main() {
    return satellite::test::runMain("test_xdg_base_dir", [] {
        std::cout << "Running XDG base directory tests...\n\n";
        testAbsoluteValueIsTheBase();
        testUnsetOrEmptyFallsBack();
        testRelativeValueIsIgnored();
    });
}
