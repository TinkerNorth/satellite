// SPDX-License-Identifier: LGPL-3.0-or-later
// core/config_io.cpp over the system's own configPath() and atomicWriteFile(): the settings from
// one start to the next, whatever the folder is called.
#include "core/config_io.h"
#include "settings_folder.h"
#include "test_util.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;
using satellite::test::keepSettingsIn;
using satellite::test::newSettingsFolder;

Config withADevice() {
    Config cfg;
    cfg.udpPort = 12345;
    PairedDevice device;
    device.id = "device-1";
    device.sharedKeyHex = std::string(64, 'a');
    cfg.pairedDevices.push_back(device);
    return cfg;
}

void testFromOneStartToTheNext() {
    TEST("before the first save there are no settings, and what is read is the defaults");
    const fs::path folder = newSettingsFolder();
    EXPECT(!configExists());
    EXPECT_EQ(loadConfig().udpPort, Config{}.udpPort);

    TEST("what is saved is there at the next start, the paired devices too");
    EXPECT(saveConfig(withADevice()));
    EXPECT(configExists());
    EXPECT(fs::is_regular_file(folder / "config.json"));
    const Config next = loadConfig();
    EXPECT_EQ(next.udpPort, 12345);
    EXPECT_EQ(next.pairedDevices.size(), size_t{1});

    TEST("settings that are no settings are read as the defaults");
    std::ofstream(folder / "config.json", std::ios::trunc) << "{ \"udpPort\": 1";
    EXPECT(configExists());
    EXPECT_EQ(loadConfig().udpPort, Config{}.udpPort);
}

void testFolder() {
    TEST("the folder is the one that the settings are in");
    const fs::path folder = newSettingsFolder();
    EXPECT(configFolder() == folder);

    TEST("a folder that cannot be made: the save fails, and what is read is the defaults");
    std::ofstream(folder / "file") << "no folder";
    keepSettingsIn(folder / "file" / "settings");
    EXPECT(!saveConfig(withADevice()));
    EXPECT(!configExists());
    EXPECT(loadConfig().pairedDevices.empty());
}

} // namespace

int main() {
    return satellite::test::runMain("test_config_io", []() -> int {
        testFromOneStartToTheNext();
        testFolder();
        return 0;
    });
}
