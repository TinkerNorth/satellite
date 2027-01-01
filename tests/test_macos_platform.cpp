// SPDX-License-Identifier: LGPL-3.0-or-later
// macOS platform suite: config persistence under ~/Library/Application
// Support, LaunchAgent autostart, and PIN rotation semantics. Mirrors
// test_linux_platform.cpp and test_windows_platform.cpp.
//
// Hermeticity: homeDir() reads $HOME first, so every test runs with HOME
// redirected into a per-test tmpdir (config and LaunchAgents plist land
// there). What launchctl would be told is written down instead
// (StartedPrograms): `launchctl load -w` would mutate the real user's launchd
// override database, which no file snapshot restores.
// PIN rotation uses the backdateClockForTest seam, never sleeps.
#include "../src/core/log_rotation.h"
#include "../src/platform/macos/config.h"
#include "../src/platform/macos/crypto.h"
#include "../src/platform/macos/login_item.h"
#include "../src/platform/posix/file_log.h"

#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "hermetic.h"
#include "private_files_cases.h"
#include "test_util.h"

// Per-test tmp dir as HOME, restored on teardown: isolates the tests from the
// real user profile and from each other (macOS analogue of the linux TempXdg).
// A tmpdir that cannot be removed is a failed test, not a stray directory
// nobody hears about.
struct TempHome {
    std::string path;
    std::filesystem::path dir;
    std::string savedHome;
    bool hadHome = false;
    TempHome() {
        const char* h = getenv("HOME");
        hadHome = (h != nullptr);
        if (hadHome) savedHome = h;
        char tmpl[] = "/tmp/satellite-test-XXXXXX";
        char* d = mkdtemp(tmpl);
        path = (d != nullptr) ? d : "";
        dir = path;
        setenv("HOME", path.c_str(), 1);
    }
    ~TempHome() {
        if (!path.empty()) satellite::test::removeTestDir(dir);
        if (hadHome) {
            setenv("HOME", savedHome.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
    }
};

static bool fileExists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}
static std::string slurp(const std::string& p) {
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The LaunchAgent plist read back with the system's own parser: the contract is
// the values launchd sees, not the serializer's line layout.
struct LaunchAgentPlist {
    CFPropertyListRef root = nullptr;

    explicit LaunchAgentPlist(const std::string& xml) {
        const std::vector<UInt8> bytes(xml.begin(), xml.end());
        CFDataRef data =
            CFDataCreate(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(bytes.size()));
        if (data == nullptr) return;
        root = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable,
                                            nullptr, nullptr);
        CFRelease(data);
    }
    ~LaunchAgentPlist() {
        if (root != nullptr) CFRelease(root);
    }
    LaunchAgentPlist(const LaunchAgentPlist&) = delete;
    LaunchAgentPlist& operator=(const LaunchAgentPlist&) = delete;

    CFTypeRef value(CFStringRef key) const {
        if (root == nullptr || CFGetTypeID(root) != CFDictionaryGetTypeID()) return nullptr;
        return CFDictionaryGetValue(static_cast<CFDictionaryRef>(root), key);
    }
    bool stringIs(CFStringRef key, CFStringRef expected) const {
        CFTypeRef v = value(key);
        return v != nullptr && CFGetTypeID(v) == CFStringGetTypeID() &&
               CFStringCompare(static_cast<CFStringRef>(v), expected, 0) == kCFCompareEqualTo;
    }
    std::optional<bool> boolean(CFStringRef key) const {
        CFTypeRef v = value(key);
        if (v == nullptr || CFGetTypeID(v) != CFBooleanGetTypeID()) return std::nullopt;
        return CFBooleanGetValue(static_cast<CFBooleanRef>(v)) != 0;
    }
    bool programEndsWith(CFStringRef suffix) const {
        CFTypeRef v = value(CFSTR("ProgramArguments"));
        if (v == nullptr || CFGetTypeID(v) != CFArrayGetTypeID()) return false;
        const auto* args = static_cast<CFArrayRef>(v);
        if (CFArrayGetCount(args) != 1) return false;
        CFTypeRef program = CFArrayGetValueAtIndex(args, 0);
        return program != nullptr && CFGetTypeID(program) == CFStringGetTypeID() &&
               CFStringHasSuffix(static_cast<CFStringRef>(program), suffix) != 0;
    }
};

// Config (de)serialization moved to nlohmann/json (core/config_json.h); the
// JSON library is unit-tested by test_json. What this suite must still pin is
// that special characters in persisted strings survive a save/load round-trip
// through the public config API.
static void testConfigEscapingRoundTrip() {
    TempHome tmp;

    Config out;
    out.networkInterface = "en0 \"quoted\" \\ backslash";
    PairedDevice d;
    d.id = "dev-special";
    d.name = std::string("name\twith\ncontrol\x01 and \"quotes\"", 30);
    d.sharedKeyHex = "00ff";
    out.pairedDevices.push_back(d);
    saveConfig(out);

    Config in = loadConfig();
    TEST("config round-trip: quotes/backslash in networkInterface survive");
    EXPECT_EQ(in.networkInterface, out.networkInterface);
    TEST("config round-trip: quotes/backslash/control in device name survive");
    EXPECT_EQ(in.pairedDevices.size(), size_t{1});
    if (in.pairedDevices.size() == 1) EXPECT_EQ(in.pairedDevices[0].name, d.name);
}

static void testConfigPath() {
    TempHome tmp;
    TEST("configPath: lives under HOME/Library/Application Support/satellite");
    std::string p = configPath();
    EXPECT(p.find(tmp.path) == 0);
    EXPECT(p.find("/Library/Application Support/satellite/config.json") != std::string::npos);

    TEST("configPath: creates parent dirs");
    EXPECT(fileExists(tmp.path + "/Library/Application Support/satellite"));
}

static void testConfigDirOverride() {
    TempHome tmp;
    const std::string dir = tmp.path + "/override";
    setenv("SATELLITE_CONFIG_DIR", dir.c_str(), 1);
    const std::string p = configPath();
    TEST("configPath: SATELLITE_CONFIG_DIR names the directory");
    EXPECT_EQ(p, dir + "/config.json");
    TEST("configPath: creates the named directory");
    EXPECT(fileExists(dir));
    unsetenv("SATELLITE_CONFIG_DIR");
    TEST("configPath: back under HOME/Library/Application Support once the variable is gone");
    EXPECT(configPath().find(tmp.path + "/Library/Application Support/satellite/") == 0);
}

static void testConfigRoundTrip() {
    TempHome tmp;

    Config out;
    out.udpPort = 12345;
    out.webPort = 23456;
    out.discPort = 45678;
    out.autoStart = true;
    out.networkInterface = "en1";
    out.allowPublicNetwork = true;
    PairedDevice d;
    d.id = "device-1";
    d.name = "Pixel 7";
    d.lastIP = "192.168.1.42";
    d.pairedAt = "2025-01-15";
    d.sharedKeyHex = "deadbeef00";
    out.pairedDevices.push_back(d);

    saveConfig(out);

    TEST("saveConfig: writes file");
    EXPECT(fileExists(configPath()));

    TEST("saveConfig: leaves no .tmp sibling behind");
    EXPECT(!fileExists(configPath() + ".tmp"));

    Config in = loadConfig();
    TEST("loadConfig: round-trips ports");
    EXPECT_EQ(in.udpPort, out.udpPort);
    EXPECT_EQ(in.webPort, out.webPort);
    EXPECT_EQ(in.discPort, out.discPort);

    TEST("loadConfig: round-trips autoStart");
    EXPECT_EQ(in.autoStart, true);

    TEST("loadConfig: round-trips networkInterface and allowPublicNetwork");
    EXPECT_EQ(in.networkInterface, std::string("en1"));
    EXPECT_EQ(in.allowPublicNetwork, true);

    TEST("loadConfig: round-trips paired devices");
    EXPECT_EQ(in.pairedDevices.size(), size_t{1});
    if (in.pairedDevices.size() == 1) {
        EXPECT_EQ(in.pairedDevices[0].id, std::string("device-1"));
        EXPECT_EQ(in.pairedDevices[0].name, std::string("Pixel 7"));
        EXPECT_EQ(in.pairedDevices[0].lastIP, std::string("192.168.1.42"));
        EXPECT_EQ(in.pairedDevices[0].pairedAt, std::string("2025-01-15"));
        EXPECT_EQ(in.pairedDevices[0].sharedKeyHex, std::string("deadbeef00"));
    }
}

// An absent discoveryBroadcastEnabled key must default to true so a pre-1.6
// config doesn't silently disable the legacy beacon.
static void testDiscoveryBroadcastConfig() {
    {
        TempHome tmp;
        Config out;
        out.discoveryBroadcastEnabled = true;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips true");
        EXPECT_EQ(in.discoveryBroadcastEnabled, true);
    }
    {
        TempHome tmp;
        Config out;
        out.discoveryBroadcastEnabled = false;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips false");
        EXPECT_EQ(in.discoveryBroadcastEnabled, false);
    }
    {
        TempHome tmp;
        // Pre-1.6 config shape: no discoveryBroadcastEnabled key.
        std::ofstream f(configPath());
        f << "{\n  \"udpPort\": 9876,\n  \"pairedDevices\": []\n}\n";
        f.close();
        Config in = loadConfig();
        TEST("loadConfig: absent discoveryBroadcastEnabled key defaults to true");
        EXPECT_EQ(in.discoveryBroadcastEnabled, true);

        TEST("loadConfig: absent networkInterface/allowPublicNetwork keep defaults");
        EXPECT_EQ(in.networkInterface, std::string(""));
        EXPECT_EQ(in.allowPublicNetwork, false);
    }
}

static void testLoadConfigMissingFile() {
    TempHome tmp;
    TEST("loadConfig: returns defaults when file missing");
    Config c = loadConfig();
    EXPECT(c.udpPort > 0);
    EXPECT(c.webPort > 0);
    EXPECT_EQ(c.autoStart, false);
    EXPECT_EQ(c.pairedDevices.size(), size_t{0});
    // Missing file yields struct defaults; the legacy beacon stays on.
    EXPECT_EQ(c.discoveryBroadcastEnabled, true);
}

// The login item of a signed Satellite.app, in the place of the system's (login_item.mm), which a
// test's program has none of.
static struct {
    bool isThere = false;
    bool isOn = false;
    int timesSet = 0;
} loginItem;

bool satellite::macos::setMainAppLoginItem(bool enable) {
    if (!loginItem.isThere) return false;
    loginItem.isOn = enable;
    loginItem.timesSet++;
    return true;
}

bool satellite::macos::getMainAppLoginItem(bool& outEnabled) {
    if (loginItem.isThere) outEnabled = loginItem.isOn;
    return loginItem.isThere;
}

static std::string linesOf(const satellite::test::StartedPrograms& started) {
    std::string lines;
    for (const std::string& line : started.lines) lines += line + "\n";
    return lines;
}

static void testAutoStartEnable() {
    TempHome tmp;
    const satellite::test::StartedPrograms started;
    std::string plist = tmp.path + "/Library/LaunchAgents/com.tinkernorth.satellite.plist";

    TEST("autoStartOwner: nobody on a clean profile");
    EXPECT(autoStartOwner() == satellite::EntryOwner::Nobody);

    setAutoStart(true);

    TEST("setAutoStart(true): creates the LaunchAgent plist, and launchd is told of it");
    EXPECT(fileExists(plist));
    EXPECT_EQ(linesOf(started), "/bin/launchctl load -w " + plist + "\n");

    TEST("autoStartOwner: ours after enable");
    EXPECT(autoStartOwner() == satellite::EntryOwner::Ours);

    std::string body = slurp(plist);
    TEST("setAutoStart(true): file is a v1.0 property list");
    EXPECT(body.find("<?xml version=\"1.0\"") != std::string::npos);
    EXPECT(body.find("<plist version=\"1.0\">") != std::string::npos);

    const LaunchAgentPlist agent(body);

    TEST("setAutoStart(true): Label is the bundle identifier");
    EXPECT(agent.stringIs(CFSTR("Label"), CFSTR("com.tinkernorth.satellite")));

    TEST("setAutoStart(true): ProgramArguments is the satellite binary and nothing after it");
    EXPECT(agent.programEndsWith(CFSTR("/satellite")));

    TEST("setAutoStart(true): runs at load, no keep-alive");
    EXPECT(agent.boolean(CFSTR("RunAtLoad")) == std::optional<bool>{true});
    EXPECT(agent.boolean(CFSTR("KeepAlive")) == std::optional<bool>{false});
}

static void testAutoStartDisable() {
    TempHome tmp;
    std::string plist = tmp.path + "/Library/LaunchAgents/com.tinkernorth.satellite.plist";
    {
        const satellite::test::StartedPrograms started;
        setAutoStart(true);
    }
    EXPECT(fileExists(plist));

    const satellite::test::StartedPrograms started;
    setAutoStart(false);

    TEST("setAutoStart(false): removes the plist, and launchd is told");
    EXPECT(!fileExists(plist));
    EXPECT_EQ(linesOf(started), "/bin/launchctl unload -w " + plist + "\n");

    TEST("autoStartOwner: nobody after disable");
    EXPECT(autoStartOwner() == satellite::EntryOwner::Nobody);
}

static void testAutoStartIdempotent() {
    TempHome tmp;
    const satellite::test::StartedPrograms started;
    TEST("setAutoStart(false): no-op when not previously enabled");
    setAutoStart(false);
    EXPECT(autoStartOwner() == satellite::EntryOwner::Nobody);

    TEST("setAutoStart(true) twice: still enabled");
    setAutoStart(true);
    setAutoStart(true);
    EXPECT(autoStartOwner() == satellite::EntryOwner::Ours);
}

// The LaunchAgent of a program at `path`, as Satellite writes its own.
static void leaveLaunchAgent(const std::string& plist, const std::string& path) {
    std::ofstream(plist) << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">"
                            "<dict><key>Label</key><string>com.tinkernorth.satellite</string>"
                            "<key>ProgramArguments</key><array><string>"
                         << path << "</string></array></dict></plist>\n";
}

static void testWhoseLaunchAgent() {
    TempHome tmp;
    const satellite::test::StartedPrograms started;
    const std::string folder = tmp.path + "/Library/LaunchAgents";
    const std::string plist = folder + "/com.tinkernorth.satellite.plist";
    std::filesystem::create_directories(folder);

    TEST("the LaunchAgent of another Satellite that is there is left alone until the person asks");
    const std::string other = tmp.path + "/other-satellite";
    std::ofstream(other) << "#!/bin/sh\n";
    leaveLaunchAgent(plist, other);
    const std::string theirs = slurp(plist);
    EXPECT(autoStartOwner() == satellite::EntryOwner::Another);
    repairAutoStart(true);
    setAutoStart(false);
    EXPECT_EQ(slurp(plist), theirs);
    EXPECT_EQ(linesOf(started), std::string());

    TEST("nobody can say whose one is that is no property list");
    std::ofstream(plist) << "no property list";
    EXPECT(autoStartOwner() == satellite::EntryOwner::Another);

    TEST("that of a program that is gone is taken over at a start, if the setting is on, and "
         "nothing is started by it now");
    leaveLaunchAgent(plist, tmp.path + "/gone/satellite");
    EXPECT(autoStartOwner() == satellite::EntryOwner::Gone);
    repairAutoStart(false);
    EXPECT(autoStartOwner() == satellite::EntryOwner::Gone);
    repairAutoStart(true);
    EXPECT(autoStartOwner() == satellite::EntryOwner::Ours);
    EXPECT_EQ(linesOf(started), std::string());
}

static void testGetExeDir() {
    TEST("getExeDir: returns an absolute path");
    std::string d = getExeDir();
    EXPECT(!d.empty());
    EXPECT(d[0] == '/' || d == ".");

    TEST("getExeDir: directory exists");
    if (d != ".") {
        struct stat st;
        EXPECT(stat(d.c_str(), &st) == 0);
        EXPECT(S_ISDIR(st.st_mode));
    }
}

static void testGetCurrentDate() {
    TEST("getCurrentDate: returns YYYY-MM-DD");
    std::string s = getCurrentDate();
    EXPECT_EQ(s.size(), size_t{10});
    if (s.size() == 10) {
        EXPECT(s[4] == '-');
        EXPECT(s[7] == '-');
    }
}

static std::vector<std::string> logFilesIn(const std::string& dir) {
    std::vector<std::string> files;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".log") files.push_back(it->path().string());
    }
    return files;
}

static void expectFileLoggerFlushes(const std::string& dir) {
    const std::string stale = dir + "/satellite-20000101.log";
    std::ofstream(stale) << "stale\n";
    std::error_code aged;
    std::filesystem::last_write_time(
        stale, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8), aged);
    EXPECT(!aged);

    lifecycle::startFileLogger(dir);
    logMsg(LogLevel::INFO, "test", "flush probe");

    TEST("flushFileLog: returns once the lines logged before the call are in the file");
    EXPECT(lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs));
    const std::vector<std::string> files = logFilesIn(dir);
    EXPECT_EQ(files.size(), size_t{1});
    if (files.size() == 1) {
        TEST("file logger: one satellite-YYYYMMDD.log per day, one line per entry");
        const std::string name = std::filesystem::path(files[0]).filename().string();
        EXPECT(name.rfind("satellite-", 0) == 0);
        EXPECT_EQ(name.size(), std::string("satellite-YYYYMMDD.log").size());
        EXPECT(slurp(files[0]).find("[INFO ] [test] flush probe\n") != std::string::npos);
    }
    TEST("file logger: a log older than the 7-day retention is deleted when the writer starts");
    EXPECT(!fileExists(stale));

    TEST("flushFileLog: a later flush delivers what was logged since the previous one");
    logMsg(LogLevel::WARN, "test", "second probe");
    EXPECT(lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs));
    if (files.size() == 1) {
        EXPECT(slurp(files[0]).find("[WARN ] [test] second probe\n") != std::string::npos);
    }

    lifecycle::stopFileLogger();

    TEST("rotateLogFile: creates .1.log and .2.log without overwriting .1.log");
    const std::filesystem::path rot = std::filesystem::path(dir) / "satellite-20260101.log";
    { std::ofstream(rot) << "first"; }
    EXPECT(satellite::rotateLogFile(rot));
    { std::ofstream(rot) << "second"; }
    EXPECT(satellite::rotateLogFile(rot));
    EXPECT_EQ(slurp((std::filesystem::path(dir) / "satellite-20260101.1.log").string()),
              std::string("first"));
    EXPECT_EQ(slurp((std::filesystem::path(dir) / "satellite-20260101.2.log").string()),
              std::string("second"));
}

static void testFileLoggerFlush() {
    TempHome home;

    TEST("flushFileLog: with no writer running it promises nothing");
    EXPECT(!lifecycle::flushFileLog(10));

    TEST("logDir: ~/Library/Logs/Satellite, created on demand");
    const std::string dir = lifecycle::logDir();
    EXPECT_EQ(dir, home.path + "/Library/Logs/Satellite");
    EXPECT(fileExists(dir));

    expectFileLoggerFlushes(dir);
}

static void testHexCodec() {
    TEST("hexEncode: known vector");
    const uint8_t in[] = {0x00, 0x0f, 0xa5, 0xff};
    EXPECT_EQ(hexEncode(in, sizeof(in)), std::string("000fa5ff"));

    TEST("hexDecode: roundtrip of hexEncode");
    uint8_t out[4] = {0};
    EXPECT(hexDecode("000fa5ff", out, sizeof(out)));
    EXPECT_EQ((int)out[0], 0x00);
    EXPECT_EQ((int)out[1], 0x0f);
    EXPECT_EQ((int)out[2], 0xa5);
    EXPECT_EQ((int)out[3], 0xff);

    TEST("hexDecode: uppercase accepted");
    uint8_t up[2] = {0};
    EXPECT(hexDecode("A5FF", up, sizeof(up)));
    EXPECT_EQ((int)up[0], 0xa5);
    EXPECT_EQ((int)up[1], 0xff);

    TEST("hexDecode: wrong length rejected");
    uint8_t two[2] = {0};
    EXPECT(!hexDecode("abc", two, sizeof(two)));

    TEST("hexDecode: non-hex rejected");
    uint8_t two2[2] = {0};
    EXPECT(!hexDecode("zz00", two2, sizeof(two2)));
}

static void testRandomHelpers() {
    TEST("randomHex: length and charset");
    std::string h = randomHex(8);
    EXPECT_EQ(h.size(), size_t{16});
    EXPECT(h.find_first_not_of("0123456789abcdef") == std::string::npos);

    TEST("randomHex: draws fresh bytes per call");
    EXPECT(randomHex(8) != h);

    TEST("randomDigits: length and charset");
    std::string d = randomDigits(4);
    EXPECT_EQ(d.size(), size_t{4});
    EXPECT(d.find_first_not_of("0123456789") == std::string::npos);
}

// PIN rotation semantics (net/pin_rotation.cpp): a 4-digit PIN rotates every
// 5 minutes; the outgoing PIN stays valid as "previous" for one more period;
// a pair or a burst of failures burns both. All time travel goes through the
// backdateClockForTest seam.
//
// Collision note: a re-mint draws 4 random digits, so a fresh PIN can
// legitimately equal the one it replaces (p = 1e-4). Assertions of the form
// "the old PIN stopped working" are therefore gated on the mint actually
// having produced different digits; the guaranteed state transitions
// (previous kept/cleared, countdown restart) carry the semantics.

// Returns a 4-digit PIN guaranteed != both snapshot PINs (flips the first
// digit of current; if that collides with previous, flips one more step).
static std::string wrongPinFor(const PinSnapshot& s) {
    std::string w = s.currentPin;
    for (int step = 1; step <= 2; step++) {
        w[0] = static_cast<char>('0' + ((s.currentPin[0] - '0') + step) % 10);
        if (w != s.previousPin) return w;
    }
    return w;
}

static void testPinSnapshotInitial() {
    PinRotation pins;
    PinSnapshot closed = pins.snapshot();
    TEST("snapshot: closed by default until operator opens a pairing window");
    EXPECT(closed.state == PinState::PinClosed);
    EXPECT(!closed.windowOpen);
    EXPECT_EQ(closed.currentPin, std::string(""));

    PinSnapshot s = pins.openWindow(4);
    TEST("snapshot: open window issues a 4-digit PIN with 120 s countdown");
    EXPECT(s.state == PinState::PinActive);
    EXPECT_EQ(s.currentPin.size(), size_t{4});
    EXPECT(s.currentPin.find_first_not_of("0123456789") == std::string::npos);
    EXPECT(s.secondsRemaining > 0 && s.secondsRemaining <= 120);
}

static void testPinRotationKeepsPrevious() {
    PinRotation pins;
    PinSnapshot before = pins.openWindow(4);
    pins.backdateClockForTest(125);
    PinSnapshot after = pins.snapshot();

    TEST("window expiry: closes after 120 s and rejects expired PIN");
    EXPECT(after.state == PinState::PinClosed);
    EXPECT_EQ(after.currentPin, std::string(""));
    EXPECT(!pins.verify(before.currentPin));
}

static void testPinStaleRotationDropsPrevious() {
    PinRotation pins;
    PinSnapshot before = pins.openWindow(4);
    pins.closeWindow();
    TEST("closeWindow: clears active PIN immediately");
    EXPECT(pins.snapshot().state == PinState::PinClosed);
    EXPECT(!pins.verify(before.currentPin));
}

static void testVerifyPinConsumesAndFlashes() {
    PinRotation pins;
    PinSnapshot s = pins.openWindow(4);

    TEST("verify: accepts the current PIN and closes window");
    EXPECT(pins.verify(s.currentPin));
    EXPECT(!pins.verify(s.currentPin));

    TEST("snapshot: flashes PinPaired right after a pair");
    PinSnapshot paired = pins.snapshot();
    EXPECT(paired.state == PinState::PinPaired);

    TEST("snapshot: PinPaired flash decays back to PinClosed");
    pins.backdateClockForTest(6); // PIN_PAIRED_HOLD_SEC is 5
    PinSnapshot decayed = pins.snapshot();
    EXPECT(decayed.state == PinState::PinClosed);
}

static void testPinRejectsWrongGuesses() {
    PinRotation pins;
    PinSnapshot s = pins.openWindow(4);

    TEST("verify: first wrong guess burns PIN and enforces backoff");
    const PinVerifyResult r = pins.verifyPin(wrongPinFor(s), "127.0.0.1");
    EXPECT(r.status == PinVerifyStatus::PinBurned);
    EXPECT_EQ(r.retryAfterSec, 2);
    EXPECT(!pins.verify(s.currentPin));
}

static void testPinBurnsAfterMaxFails() {
    PinRotation pins;
    pins.openWindow(4);
    TEST("burn: wrong-length input also burns the PIN and triggers backoff");
    const PinVerifyResult r = pins.verifyPin("99999", "127.0.0.1");
    EXPECT(r.status == PinVerifyStatus::PinBurned);
    EXPECT(r.retryAfterSec >= 2);
    EXPECT(pins.snapshot().state == PinState::PinBurned);
}

static void testNarrowPrivateFiles() {
    TempHome tmp;
    private_files_cases::run(tmp.path);
}

static void testAutoStartLegacyPlistUpgradeWithManagedLoginItem() {
    TempHome tmp;
    const satellite::test::StartedPrograms started;
    const std::string plist = tmp.path + "/Library/LaunchAgents/com.tinkernorth.satellite.plist";

    // Simulate a v2.4 -> v2.5 upgrade: legacy LaunchAgent plist already exists
    // on disk while SMAppService has not yet been registered (managed == false).
    setAutoStart(true);
    EXPECT(fileExists(plist));

    loginItem = {.isThere = true, .isOn = false, .timesSet = 0};
    TEST("autoStartOwner: ours when SMAppService is off but our legacy LaunchAgent plist still "
         "exists");
    EXPECT(autoStartOwner() == satellite::EntryOwner::Ours);

    TEST("setAutoStart(false): unregisters SMAppService and removes legacy LaunchAgent plist");
    setAutoStart(false);
    EXPECT(!fileExists(plist));
    EXPECT(autoStartOwner() == satellite::EntryOwner::Nobody);
    EXPECT_EQ(loginItem.timesSet, 1);

    TEST("setAutoStart(true): migrates to SMAppService and cleans up any legacy plist");
    // Put back a legacy plist to verify enabling removes it (no double-launch).
    loginItem.isThere = false;
    setAutoStart(true);
    EXPECT(fileExists(plist));
    loginItem.isThere = true;
    setAutoStart(true);
    EXPECT(!fileExists(plist));
    EXPECT(autoStartOwner() == satellite::EntryOwner::Ours);
    loginItem = {};
}

static void testBundleInfoPlistTemplate() {
    const std::string plist = slurp(MACOS_INFO_PLIST_IN);
    TEST("macOS Info.plist template: declares LSUIElement=true, copyright, and audio capture "
         "usage");
    EXPECT(!plist.empty());
    EXPECT(plist.find("<key>LSUIElement</key>") != std::string::npos);
    EXPECT(plist.find("<true/>") != std::string::npos);
    EXPECT(plist.find("<key>NSHumanReadableCopyright</key>") != std::string::npos);
    EXPECT(plist.find("<key>NSAudioCaptureUsageDescription</key>") != std::string::npos);
}

int main() {
    return satellite::test::runMain("test_macos_platform", []() -> int {
        std::cout << "Running macOS platform tests...\n\n";

        if (!sodiumInit()) {
            std::cerr << "sodium init failed\n";
            return 1;
        }

        testConfigEscapingRoundTrip();
        testConfigPath();
        testConfigDirOverride();
        testNarrowPrivateFiles();
        testConfigRoundTrip();
        testDiscoveryBroadcastConfig();
        testLoadConfigMissingFile();
        testAutoStartEnable();
        testAutoStartDisable();
        testAutoStartIdempotent();
        testWhoseLaunchAgent();
        testAutoStartLegacyPlistUpgradeWithManagedLoginItem();
        testBundleInfoPlistTemplate();
        testGetExeDir();
        testGetCurrentDate();
        testFileLoggerFlush();
        testHexCodec();
        testRandomHelpers();
        testPinSnapshotInitial();
        testPinRotationKeepsPrevious();
        testPinStaleRotationDropsPrevious();
        testVerifyPinConsumesAndFlashes();
        testPinRejectsWrongGuesses();
        testPinBurnsAfterMaxFails();
        return 0;
    });
}
