// SPDX-License-Identifier: LGPL-3.0-or-later
// net/config_io.cpp over the system's own configPath(): the settings from one start to the next,
// whatever the folder is called, and what a start finds where the file is not as it was left.
#include "core/config_json.h"
#include "core/file_util.h"
#include "net/config_io.h"
#include "settings_folder.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace {

namespace fs = std::filesystem;
using satellite::FileState;
using satellite::isSameConfig;
using satellite::StartFrom;
using satellite::test::keepSettingsIn;
using satellite::test::newSettingsFolder;
using satellite::test::Unreadable;

Config withADevice() {
    Config cfg;
    cfg.udpPort = 12345;
    cfg.discoveryBroadcastEnabled = false;
    cfg.networkInterface = "Eth \"quoted\" \\ backslash";
    PairedDevice device;
    device.id = "device-1";
    device.name = std::string("name\twith\ncontrol\x01 and \"quotes\"", 30);
    device.sharedKeyHex = std::string(64, 'a');
    cfg.pairedDevices.push_back(device);
    return cfg;
}

void put(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

// One start and its first save, as the product does both with one ConfigFile.
bool saveOnce(const Config& cfg) {
    ConfigFile file;
    file.load();
    return file.save(cfg);
}

void testFromOneStartToTheNext() {
    TEST("before the first save there are no settings, and what is found is the defaults");
    const fs::path folder = newSettingsFolder();
    const LoadedConfig first = ConfigFile().load();
    EXPECT(first.file == FileState::Absent && first.from == StartFrom::Nothing);
    EXPECT(first.isSettled && isSameConfig(first.config, Config{}));
    EXPECT(!first.notice());
    EXPECT(!fs::exists(folder / "config.json"));

    TEST("what is saved is there at the next start, letters, devices and all");
    EXPECT(saveOnce(withADevice()));
    EXPECT(!fs::exists(folder / "config.json.tmp"));
    const LoadedConfig next = ConfigFile().load();
    EXPECT(next.file == FileState::Read && next.from == StartFrom::File);
    EXPECT(next.isSettled && isSameConfig(next.config, withADevice()));
    EXPECT(!next.notice());

    TEST("settings that an older Satellite wrote, which had fewer: the rest are the defaults, and "
         "they have a copy from now on");
    newSettingsFolder();
    const fs::path old = configFolder() / "config.json";
    put(old, "{\n  \"udpPort\": 9999,\n  \"pairedDevices\": []\n}\n");
    const LoadedConfig older = ConfigFile().load();
    EXPECT_EQ(older.config.udpPort, 9999);
    EXPECT(older.config.discoveryBroadcastEnabled);
    EXPECT(fs::exists(configFolder() / "config.json.bak"));
}

void testFileThatIsNoSettings() {
    const Config saved = withADevice();
    for (const char* const bytes : {"", "{ \"udpPort\": 1", "[1, 2]", "null"}) {
        const fs::path folder = newSettingsFolder();
        EXPECT(saveOnce(saved));

        TEST(std::string("where the file has '") + bytes +
             "' it starts from the copy, says so, and "
             "keeps the file");
        put(folder / "config.json", bytes);
        const LoadedConfig found = ConfigFile().load();
        EXPECT(found.file == FileState::Damaged && found.from == StartFrom::Copy);
        EXPECT(isSameConfig(found.config, saved));
        const std::string kept = satellite::utf8FromPath(folder / "config.json.damaged-1");
        EXPECT(found.notice() ==
               (satellite::FileNotice{satellite::FileTrouble::SettingsFromCopy, kept}));
        EXPECT_EQ(satellite::readFileString(folder / "config.json.damaged-1"), std::string(bytes));
        EXPECT(ConfigFile().load().from == StartFrom::File);

        TEST(std::string("and where it has '") + bytes +
             "' and there is no copy, from the defaults");
        put(folder / "config.json", bytes);
        fs::remove(folder / "config.json.bak");
        const LoadedConfig lost = ConfigFile().load();
        EXPECT(lost.from == StartFrom::Nothing && lost.isSettled);
        EXPECT(lost.config.pairedDevices.empty());
        EXPECT(lost.notice() && lost.notice()->trouble == satellite::FileTrouble::SettingsLost);
        EXPECT(fs::exists(folder / "config.json.damaged-2"));
    }

    TEST("a file that somebody has taken away: it starts from the copy, and says so");
    const fs::path folder = newSettingsFolder();
    EXPECT(saveOnce(saved));
    fs::remove(folder / "config.json");
    const LoadedConfig gone = ConfigFile().load();
    EXPECT(isSameConfig(gone.config, saved));
    EXPECT(gone.notice() && gone.notice()->trouble == satellite::FileTrouble::SettingsGone);
}

void testFileThatCannotBeRead() {
    const Config saved = withADevice();
    const fs::path folder = newSettingsFolder();
    const fs::path path = folder / "config.json";
    EXPECT(saveOnce(saved));
    const std::string bytes = satellite::readFileString(path);

    TEST("a file that cannot be read: it starts from the copy, and saves nothing over the file");
    ConfigFile file;
    {
        const Unreadable held(path);
        const LoadedConfig found = file.load();
        EXPECT(found.isKnown() && !found.isSettled);
        EXPECT(isSameConfig(found.config, saved));
        EXPECT(found.notice() &&
               found.notice()->trouble == satellite::FileTrouble::SettingsUnsaved);
        EXPECT(!file.save(Config{}));
    }
    EXPECT(!file.save(Config{}));
    EXPECT_EQ(satellite::readFileString(path), bytes);

    TEST("nor is the copy to be had: nobody knows the settings, and nothing is saved either");
    {
        const Unreadable held(path);
        const Unreadable copyHeld(folder / "config.json.bak");
        const LoadedConfig found = file.load();
        EXPECT(!found.isKnown());
        EXPECT(found.notice() && found.notice()->trouble == satellite::FileTrouble::SettingsUnread);
        EXPECT(!file.save(Config{}));
    }
    EXPECT(!file.save(Config{}));
    EXPECT_EQ(satellite::readFileString(path), bytes);

    TEST("once they can be read they are all there, and can be saved");
    const LoadedConfig after = file.load();
    EXPECT(after.isSettled && isSameConfig(after.config, saved));
    EXPECT(file.save(Config{}));
    EXPECT(ConfigFile().load().config.pairedDevices.empty());
}

void testFolder() {
    TEST("the folder is the one that the settings are in");
    const fs::path folder = newSettingsFolder();
    EXPECT(configFolder() == folder);

    TEST("a folder that cannot be made: nobody knows the settings, and the save fails");
    std::ofstream(folder / "file") << "no folder";
    keepSettingsIn(folder / "file" / "settings");
    ConfigFile file;
    EXPECT(!file.load().isKnown());
    EXPECT(!file.save(withADevice()));
}

} // namespace

int main() {
    return satellite::test::runMain("test_config_io", []() -> int {
        satellite::test::beNobodySpecial();
        testFromOneStartToTheNext();
        testFileThatIsNoSettings();
        testFileThatCannotBeRead();
        testFolder();
        return 0;
    });
}
