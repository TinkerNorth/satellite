// SPDX-License-Identifier: LGPL-3.0-or-later
// net/machine_id.cpp: what an id is, and the one that lasts beside the settings.
#include "../src/net/machine_id.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "settings_folder.h"
#include "test_util.h"
#include "unreadable_file.h"

using satellite::test::Unreadable;

static void test_accepts_canonical() {
    TEST("isValidMachineId: accepts a 32-char lowercase-hex id");
    EXPECT(isValidMachineId("0123456789abcdef0123456789abcdef"));
    EXPECT(isValidMachineId("ffffffffffffffffffffffffffffffff"));
    EXPECT(isValidMachineId("00000000000000000000000000000000"));
}

static void test_rejects_wrong_length() {
    TEST("isValidMachineId: rejects wrong length");
    EXPECT(!isValidMachineId(""));
    EXPECT(!isValidMachineId("0123456789abcdef0123456789abcde"));   // 31
    EXPECT(!isValidMachineId("0123456789abcdef0123456789abcdef0")); // 33
}

static void test_rejects_non_lowercase_hex() {
    TEST("isValidMachineId: rejects uppercase and non-hex chars (regenerate on junk)");
    EXPECT(!isValidMachineId("0123456789ABCDEF0123456789abcdef")); // uppercase
    EXPECT(!isValidMachineId("0123456789abcdef0123456789abcdeg")); // 'g'
    EXPECT(!isValidMachineId("0123456789abcdef0123456789abcde ")); // trailing space
    EXPECT(!isValidMachineId("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz")); // all non-hex
}

static std::string firstLineOf(const std::filesystem::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}

static void test_lasts() {
    const std::filesystem::path file = satellite::test::newSettingsFolder() / "machine-id";
    TEST("machineIdIn: the first start makes an id, and the next ones find it");
    const std::string id = machineIdIn(file);
    EXPECT(isValidMachineId(id));
    EXPECT_EQ(firstLineOf(file), id);
    EXPECT_EQ(machineIdIn(file), id);

    TEST("machineIdIn: an editor's line ends and blanks behind an id do not count");
    std::ofstream(file, std::ios::binary | std::ios::trunc) << id << "  \r\nmore\r\n";
    EXPECT_EQ(machineIdIn(file), id);

    std::filesystem::path copy = file;
    copy += ".bak";
    for (const char* const junk : {"", "\n", "0123", "0123456789ABCDEF0123456789ABCDEF\n"}) {
        std::ofstream(file, std::ios::trunc) << id;
        EXPECT_EQ(machineIdIn(file), id);

        TEST("machineIdIn: what is no id gives way to the one in the copy, and this PC stays "
             "itself");
        std::ofstream(file, std::ios::trunc) << junk;
        EXPECT_EQ(machineIdIn(file), id);
        EXPECT_EQ(firstLineOf(file), id);

        TEST("machineIdIn: without a copy it is kept under another name, and a new id is made");
        std::ofstream(file, std::ios::trunc) << junk;
        std::filesystem::remove(copy);
        const std::string made = machineIdIn(file);
        EXPECT(isValidMachineId(made) && made != id);
        EXPECT_EQ(firstLineOf(file), made);
    }

    TEST("machineIdIn: where none can be kept there is none, or each start would have another");
    EXPECT_EQ(machineIdIn(file / "none" / "machine-id"), std::string());
}

static void test_held() {
    const std::filesystem::path file = satellite::test::newSettingsFolder() / "machine-id";
    std::filesystem::path copy = file;
    copy += ".bak";
    const std::string id = machineIdIn(file);
    TEST("machineIdIn: an id that cannot be read comes from its copy, and is not replaced");
    {
        const Unreadable held(file);
        EXPECT_EQ(machineIdIn(file), id);

        TEST("machineIdIn: nor is one made where the copy cannot be read either");
        const Unreadable copyHeld(copy);
        EXPECT_EQ(machineIdIn(file), std::string());
    }
    EXPECT_EQ(firstLineOf(file), id);
    EXPECT_EQ(machineIdIn(file), id);
}

static void test_beside_the_settings() {
    TEST("ensureMachineId: it is the id beside the settings, for as long as the program runs");
    const std::filesystem::path folder = satellite::test::newSettingsFolder();
    std::ofstream(folder / "machine-id") << "0123456789abcdef0123456789abcdef";
    {
        const Unreadable held(folder / "machine-id");
        EXPECT_EQ(ensureMachineId(), std::string());
    }
    const std::string id = ensureMachineId();
    EXPECT_EQ(id, std::string("0123456789abcdef0123456789abcdef"));
    satellite::test::newSettingsFolder();
    EXPECT_EQ(ensureMachineId(), id);
}

int main() {
    return satellite::test::runMain("test_machine_id", [] {
        std::cout << "Running machine_id tests...\n\n";
        satellite::test::beNobodySpecial();
        test_accepts_canonical();
        test_rejects_wrong_length();
        test_rejects_non_lowercase_hex();
        test_lasts();
        test_held();
        test_beside_the_settings();
    });
}
