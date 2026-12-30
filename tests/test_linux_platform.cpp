// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../src/core/log_rotation.h"
#include "../src/platform/linux/config.h"
#include "../src/platform/linux/desktop_exec.h"
#include "../src/platform/linux/gamepad_adapter.h"
#include "../src/platform/linux/netlink_rejoin.h"
#include "../src/platform/linux/update_helper_script.h"
#include "../src/platform/posix/file_log.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "hermetic.h"
#include "private_files_cases.h"
#include "test_util.h"

#include <spawn.h>

extern char** environ;

namespace {

// Runs `script` under /bin/bash without a shell parsing its path, and returns
// its exit status, or -1 when it could not be started or did not exit.
int runBash(const std::string& script) {
    std::string bash = "/bin/bash";
    std::string path = script;
    char* argv[] = {bash.data(), path.data(), nullptr};
    pid_t pid = 0;
    auto* const start = satellite::test::systems(&::posix_spawn, "posix_spawn");
    if (start(&pid, argv[0], nullptr, nullptr, argv, environ) != 0) return -1;
    int status = 0;
    pid_t waited = 0;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

} // namespace

// A filesystem that takes nothing and names no error, as one in userspace can. It does name one
// at the hundredth call, so that a writer that keeps asking comes to an end.
static std::atomic<bool> writesTakeNothing{false};
static std::atomic<int> writesAsked{0};

extern "C" ssize_t write(int fd, const void* buf, size_t n) {
    if (!writesTakeNothing) return syscall(SYS_write, fd, buf, n);
    if (++writesAsked < 100) return 0;
    errno = EIO;
    return -1;
}

// Fixture teardown: a tmpdir that cannot be removed is a failed test, not a
// stray directory nobody hears about.
static void removeTree(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    EXPECT(!ec);
    if (ec) std::cerr << "  remove_all(" << path << "): " << ec.message() << "\n";
}

// Per-test tmp dir as XDG_CONFIG_HOME, removed on teardown: isolates tests from
// the real user config and from each other.
struct TempXdg {
    std::string path;
    TempXdg() {
        char tmpl[] = "/tmp/satellite-test-XXXXXX";
        char* d = mkdtemp(tmpl);
        path = (d != nullptr) ? d : "";
        setenv("XDG_CONFIG_HOME", path.c_str(), 1);
    }
    ~TempXdg() {
        if (!path.empty()) removeTree(path);
        unsetenv("XDG_CONFIG_HOME");
    }
};

static bool fileExists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}
static unsigned modeOf(const std::string& p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0 ? static_cast<unsigned>(st.st_mode & 0777U) : 0U;
}

// HOME and the three XDG variables Satellite reads, set for one test and put
// back after it.
class XdgEnv {
  public:
    explicit XdgEnv(const std::string& home) {
        for (const char* name : NAMES) saved_.emplace_back(name, valueOf(getenv(name)));
        setenv("HOME", home.c_str(), 1);
        for (const char* name : NAMES) {
            if (std::string(name) != "HOME") unsetenv(name);
        }
    }
    XdgEnv(const XdgEnv&) = delete;
    XdgEnv& operator=(const XdgEnv&) = delete;
    ~XdgEnv() {
        for (const auto& [name, value] : saved_) {
            if (value.has_value()) {
                setenv(name, value->c_str(), 1);
            } else {
                unsetenv(name);
            }
        }
    }

  private:
    static constexpr const char* NAMES[] = {"HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
                                            "XDG_STATE_HOME"};
    std::vector<std::pair<const char*, std::optional<std::string>>> saved_;

    static std::optional<std::string> valueOf(const char* raw) {
        return raw != nullptr ? std::optional<std::string>(raw) : std::nullopt;
    }
};

static std::string slurp(const std::string& p) {
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Config (de)serialization moved to nlohmann/json (core/config_json.h); the
// JSON library is unit-tested by test_json. What this suite must still pin is
// that special characters in persisted strings survive a save/load round-trip
// through the public config API.
static void testConfigEscapingRoundTrip() {
    TempXdg tmp;

    Config out;
    out.networkInterface = "Eth \"quoted\" \\ backslash";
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
    TempXdg tmp;
    TEST("configPath: lives under XDG_CONFIG_HOME/satellite");
    std::string p = configPath();
    EXPECT(p.find(tmp.path) == 0);
    EXPECT(p.find("/satellite/config.json") != std::string::npos);

    TEST("configPath: creates parent dirs");
    EXPECT(fileExists(tmp.path + "/satellite"));
}

static void testConfigDirOverride() {
    TempXdg tmp;
    const std::string dir = tmp.path + "/override";
    setenv("SATELLITE_CONFIG_DIR", dir.c_str(), 1);
    const std::string p = configPath();
    TEST("configPath: SATELLITE_CONFIG_DIR names the directory");
    EXPECT_EQ(p, dir + "/config.json");
    TEST("configPath: creates the named directory");
    EXPECT(fileExists(dir));
    unsetenv("SATELLITE_CONFIG_DIR");
    TEST("configPath: back under XDG_CONFIG_HOME once the variable is gone");
    EXPECT(configPath().find(tmp.path + "/satellite/") == 0);
}

static void testAtomicWriteFile() {
    TempXdg tmp;
    std::string path = tmp.path + "/atomic_test.json";
    std::string tmpPath = path + ".tmp";

    TEST("atomicWriteFile: writes the exact bytes");
    EXPECT(atomicWriteFile(path, "hello world"));
    EXPECT(fileExists(path));
    EXPECT_EQ(slurp(path), std::string("hello world"));

    TEST("atomicWriteFile: leaves no .tmp behind");
    EXPECT(!fileExists(tmpPath));

    TEST("atomicWriteFile: replaces existing content");
    EXPECT(atomicWriteFile(path, "second payload, a different length"));
    EXPECT_EQ(slurp(path), std::string("second payload, a different length"));
    EXPECT(!fileExists(tmpPath));

    TEST("atomicWriteFile: preserves embedded NULs and newlines");
    std::string payload("a\0b\nc", 5);
    EXPECT(atomicWriteFile(path, payload));
    EXPECT_EQ(slurp(path), payload);

    TEST("atomicWriteFile: handles empty content");
    EXPECT(atomicWriteFile(path, ""));
    EXPECT(fileExists(path));
    EXPECT_EQ(slurp(path), std::string(""));

    TEST("atomicWriteFile: the file is owner-only, even replacing a wider one");
    EXPECT(chmod(path.c_str(), 0644) == 0);
    EXPECT(atomicWriteFile(path, "owner only"));
    EXPECT_EQ(modeOf(path), 0600U);

    TEST("atomicWriteFile: a leftover .tmp with wider bits does not widen the file");
    {
        std::ofstream leftover(tmpPath);
        leftover << "stale";
    }
    EXPECT(chmod(tmpPath.c_str(), 0666) == 0);
    EXPECT(atomicWriteFile(path, "still owner only"));
    EXPECT_EQ(modeOf(path), 0600U);

    TEST("H3: atomicWriteFile refuses a symlink .tmp (O_NOFOLLOW)");
    const std::string victim = tmp.path + "/victim.txt";
    EXPECT(atomicWriteFile(victim, "untouched"));
    EXPECT(symlink(victim.c_str(), tmpPath.c_str()) == 0);
    EXPECT(!atomicWriteFile(path, "overwrite-via-link"));
    EXPECT_EQ(slurp(victim), std::string("untouched"));
    EXPECT(unlink(tmpPath.c_str()) == 0);
}

static void testAtomicWriteFileWhereNothingIsTaken() {
    TempXdg tmp;
    const std::string path = tmp.path + "/atomic_test.json";
    EXPECT(atomicWriteFile(path, "kept"));

    TEST("atomicWriteFile: a write() that takes nothing fails the save, and the old file stays");
    writesTakeNothing = true;
    const bool saved = atomicWriteFile(path, "lost");
    writesTakeNothing = false;
    EXPECT(!saved);
    EXPECT_EQ(writesAsked.load(), 1);
    EXPECT_EQ(slurp(path), std::string("kept"));
    EXPECT(!fileExists(path + ".tmp"));
}

static void testConfigRoundTrip() {
    TempXdg tmp;

    Config out;
    out.udpPort = 12345;
    out.webPort = 23456;
    out.discPort = 45678;
    out.autoStart = true;
    out.networkInterface = "Ethernet 2";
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
    EXPECT_EQ(in.networkInterface, std::string("Ethernet 2"));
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
        TempXdg tmp;
        Config out;
        out.discoveryBroadcastEnabled = true;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips true");
        EXPECT_EQ(in.discoveryBroadcastEnabled, true);
    }
    {
        TempXdg tmp;
        Config out;
        out.discoveryBroadcastEnabled = false;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips false");
        EXPECT_EQ(in.discoveryBroadcastEnabled, false);
    }
    {
        TempXdg tmp;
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
    TempXdg tmp;
    TEST("loadConfig: returns defaults when file missing");
    Config c = loadConfig();
    EXPECT(c.udpPort > 0);
    EXPECT(c.webPort > 0);
    EXPECT_EQ(c.autoStart, false);
    EXPECT_EQ(c.pairedDevices.size(), size_t{0});
    // Missing file yields struct defaults; the legacy beacon stays on.
    EXPECT_EQ(c.discoveryBroadcastEnabled, true);
}

static void testAutoStartEnable() {
    TempXdg tmp;
    std::string desktop = tmp.path + "/autostart/satellite.desktop";

    TEST("getAutoStart: false on a clean profile");
    EXPECT_EQ(getAutoStart(), false);

    setAutoStart(true);

    TEST("setAutoStart(true): creates the .desktop file");
    EXPECT(fileExists(desktop));

    TEST("getAutoStart: true after enable");
    EXPECT_EQ(getAutoStart(), true);

    std::string body = slurp(desktop);
    TEST("setAutoStart(true): file is a Desktop Entry");
    EXPECT(body.find("[Desktop Entry]") != std::string::npos);
    EXPECT(body.find("Type=Application") != std::string::npos);

    TEST("setAutoStart(true): Exec line points at the satellite binary");
    EXPECT(body.find("Exec=") != std::string::npos);
    EXPECT(body.find("/satellite") != std::string::npos);

    TEST("setAutoStart(true): Name is APP_TITLE");
    EXPECT(body.find(std::string("Name=") + APP_TITLE) != std::string::npos);

    TEST("setAutoStart(true): opts into GNOME autostart");
    EXPECT(body.find("X-GNOME-Autostart-enabled=true") != std::string::npos);
}

static void testAutoStartAppImageAndQuoting() {
    TempXdg tmp;
    const std::string desktop = tmp.path + "/autostart/satellite.desktop";
    const char* prior = getenv("APPIMAGE");
    const std::optional<std::string> saved =
        prior != nullptr ? std::optional<std::string>(prior) : std::nullopt;

    setenv("APPIMAGE", "/home/user/My Apps/Satellite 2.5.0.AppImage", 1);
    setAutoStart(true);
    const std::string body = slurp(desktop);
    setAutoStart(false);

    if (saved.has_value()) {
        setenv("APPIMAGE", saved->c_str(), 1);
    } else {
        unsetenv("APPIMAGE");
    }

    TEST("setAutoStart(true): prefers $APPIMAGE and quotes spaced paths");
    EXPECT(body.find("Exec=\"/home/user/My Apps/Satellite 2.5.0.AppImage\"\n") !=
           std::string::npos);

    TEST("desktop_exec: escapes quotes, dollar signs, backticks, backslashes, and percent signs");
    EXPECT_EQ(satellite::linuxos::resolveAutostartExec(nullptr, "/opt/My Apps/satellite"),
              std::string("\"/opt/My Apps/satellite\""));
    EXPECT_EQ(satellite::linuxos::escapeDesktopExecArg("/tmp/a \"b\" $c `d` \\e %f"),
              std::string("\"/tmp/a \\\"b\\\" \\$c \\`d\\` \\\\e %%f\""));
}

static void testAutoStartDisable() {
    TempXdg tmp;
    std::string desktop = tmp.path + "/autostart/satellite.desktop";

    setAutoStart(true);
    EXPECT(fileExists(desktop));

    setAutoStart(false);

    TEST("setAutoStart(false): removes the .desktop file");
    EXPECT(!fileExists(desktop));

    TEST("getAutoStart: false after disable");
    EXPECT_EQ(getAutoStart(), false);
}

static void testAutoStartIdempotent() {
    TempXdg tmp;
    TEST("setAutoStart(false): no-op when not previously enabled");
    setAutoStart(false);
    EXPECT_EQ(getAutoStart(), false);

    TEST("setAutoStart(true) twice: still enabled");
    setAutoStart(true);
    setAutoStart(true);
    EXPECT_EQ(getAutoStart(), true);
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
    TempXdg tmp;
    setenv("XDG_STATE_HOME", tmp.path.c_str(), 1);

    TEST("flushFileLog: with no writer running it promises nothing");
    EXPECT(!lifecycle::flushFileLog(10));

    TEST("logDir: $XDG_STATE_HOME/satellite/logs, created on demand");
    const std::string dir = lifecycle::logDir();
    EXPECT_EQ(dir, tmp.path + "/satellite/logs");
    EXPECT(fileExists(dir));

    expectFileLoggerFlushes(dir);
    unsetenv("XDG_STATE_HOME");
}

static void testLogDirDefault() {
    TempXdg tmp;
    const char* home = getenv("HOME");
    const bool hadHome = home != nullptr;
    const std::string savedHome = hadHome ? home : "";
    setenv("HOME", tmp.path.c_str(), 1);
    unsetenv("XDG_STATE_HOME");

    TEST("logDir: ~/.local/state/satellite/logs when XDG_STATE_HOME is unset");
    EXPECT_EQ(lifecycle::logDir(), tmp.path + "/.local/state/satellite/logs");

    if (hadHome) {
        setenv("HOME", savedHome.c_str(), 1);
    } else {
        unsetenv("HOME");
    }
}

// A directory of the test's own for the uinput sysfs-proxy writes, so the test
// never touches /tmp/satellite (which a real daemon may use).
struct TempProxyDir {
    std::string path;
    TempProxyDir() {
        char tmpl[] = "/tmp/satellite-proxy-XXXXXX";
        char* d = mkdtemp(tmpl);
        path = (d != nullptr) ? d : "";
    }
    ~TempProxyDir() {
        if (!path.empty()) removeTree(path);
    }
};

static void testSubmitBatteryWritesProxyFile() {
    TempProxyDir tmp;
    GamepadAdapter adapter(tmp.path);

    BatteryReport r;
    r.level = 73;
    r.status = BATTERY_STATUS_DISCHARGING;
    bool ok = adapter.submitBattery(/*serial=*/7, r);

    TEST("submitBattery: returns true without performing receive-thread filesystem I/O");
    EXPECT(ok);

    std::string path = tmp.path + "/controller7/battery";
    EXPECT(!fileExists(path));

    TEST("refreshIdleInput: flushes queued battery mailbox to per-controller file");
    EXPECT(adapter.flushPendingBattery());
    EXPECT(fileExists(path));

    std::string body = slurp(path);
    TEST("submitBattery: file contains wire-encoded level + status");
    EXPECT(body.find("level=73") != std::string::npos);
    EXPECT(body.find("status=1") != std::string::npos);
}

static void testSubmitBatteryUnknownLevel() {
    TempProxyDir tmp;
    GamepadAdapter adapter(tmp.path);

    BatteryReport r;
    r.level = BATTERY_LEVEL_UNKNOWN; // 0xFF / 255
    r.status = BATTERY_STATUS_UNKNOWN;
    bool ok = adapter.submitBattery(/*serial=*/3, r);

    TEST("submitBattery: accepts BATTERY_LEVEL_UNKNOWN sentinel and flushes on maintenance");
    EXPECT(ok);
    EXPECT(adapter.flushPendingBattery());
    std::string body = slurp(tmp.path + "/controller3/battery");
    EXPECT(body.find("level=255") != std::string::npos);
    EXPECT(body.find("status=0") != std::string::npos);
}

static void testSetLightbarCallbackWritesProxyFile() {
    TempProxyDir tmp;
    GamepadAdapter adapter(tmp.path);

    int innerCalls = 0;
    uint32_t gotSerial = 0;
    uint8_t gotR = 0, gotG = 0, gotB = 0;
    adapter.setLightbarCallback([&](uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
        ++innerCalls;
        gotSerial = serial;
        gotR = r;
        gotG = g;
        gotB = b;
    });

    // Install alone must not synthesize an invocation; nothing drives the sink
    // until a colour change actually fires.
    TEST("setLightbarCallback: install does not synchronously invoke inner sink");
    EXPECT_EQ(innerCalls, 0);

    adapter.invokeLightbarForTest(/*serial=*/5, 0xFF, 0x80, 0xC0);

    TEST("setLightbarCallback: wrapper forwards to inner sink");
    EXPECT_EQ(innerCalls, 1);
    EXPECT_EQ(gotSerial, uint32_t{5});
    EXPECT_EQ(int(gotR), 0xFF);
    EXPECT_EQ(int(gotG), 0x80);
    EXPECT_EQ(int(gotB), 0xC0);

    std::string path = tmp.path + "/controller5/lightbar";
    TEST("setLightbarCallback: wrapper writes RRGGBB to per-controller lightbar file");
    EXPECT(fileExists(path));
    std::string body = slurp(path);
    EXPECT_EQ(body, std::string("FF80C0\n"));
}

// The mirror's directory is the adapter's to know: an environment variable
// cannot move where the daemon writes.
static void testProxyDirIgnoresTheEnvironment() {
    TempProxyDir own;
    TempProxyDir elsewhere;
    setenv("SATELLITE_SYSFS_PROXY_DIR", elsewhere.path.c_str(), 1);
    GamepadAdapter adapter(own.path);
    BatteryReport r;
    r.level = 50;
    const bool ok = adapter.submitBattery(/*serial=*/2, r) && adapter.flushPendingBattery();
    unsetenv("SATELLITE_SYSFS_PROXY_DIR");

    TEST("sysfs proxy: SATELLITE_SYSFS_PROXY_DIR does not move the mirror");
    EXPECT(ok);
    EXPECT(fileExists(own.path + "/controller2/battery"));
    EXPECT(!fileExists(elsewhere.path + "/controller2/battery"));
}

// /tmp is shared, so the mirror writes only into directories this user owns
// and nobody else can write, and never through a symlink: another account
// cannot point it at a file of ours.
static bool writeFile(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary);
    f << text;
    return f.good();
}

static void testProxyRefusesASymlinkedBase() {
    TempProxyDir real;
    TempProxyDir holder;
    const std::string link = holder.path + "/base";
    TEST("sysfs proxy: a base directory that is a symlink is refused");
    EXPECT(symlink(real.path.c_str(), link.c_str()) == 0);
    GamepadAdapter adapter(link);
    EXPECT(adapter.submitBattery(/*serial=*/1, BatteryReport{}));
    EXPECT(!adapter.flushPendingBattery());
    EXPECT(!fileExists(real.path + "/controller1/battery"));
}

static void testProxyRefusesAWritableBase() {
    TempProxyDir base;
    TEST("sysfs proxy: a base directory others can write is refused");
    EXPECT(chmod(base.path.c_str(), 0777) == 0);
    GamepadAdapter adapter(base.path);
    EXPECT(adapter.submitBattery(/*serial=*/1, BatteryReport{}));
    EXPECT(!adapter.flushPendingBattery());
    EXPECT(!fileExists(base.path + "/controller1/battery"));
}

static void testProxyRefusesASymlinkedControllerDir() {
    TempProxyDir base;
    TempProxyDir elsewhere;
    TEST("sysfs proxy: a controller directory that is a symlink is refused");
    EXPECT(symlink(elsewhere.path.c_str(), (base.path + "/controller1").c_str()) == 0);
    GamepadAdapter adapter(base.path);
    EXPECT(adapter.submitBattery(/*serial=*/1, BatteryReport{}));
    EXPECT(!adapter.flushPendingBattery());
    EXPECT(!fileExists(elsewhere.path + "/battery"));
}

static void testProxyRefusesASymlinkedFile() {
    TempProxyDir base;
    TempProxyDir outside;
    const std::string victim = outside.path + "/victim";
    TEST("sysfs proxy: a mirror file that is a symlink is refused, its target untouched");
    EXPECT(writeFile(victim, "keep\n"));
    EXPECT(mkdir((base.path + "/controller1").c_str(), 0755) == 0);
    EXPECT(symlink(victim.c_str(), (base.path + "/controller1/battery").c_str()) == 0);
    GamepadAdapter adapter(base.path);
    EXPECT(adapter.submitBattery(/*serial=*/1, BatteryReport{}));
    EXPECT(!adapter.flushPendingBattery());
    EXPECT_EQ(slurp(victim), std::string("keep\n"));
}

// Builds one netlink message of `type` with a zeroed payload of `payloadLen`
// bytes at `out`, returning the aligned length consumed. Mirrors how the
// kernel packs multi-message batches (each header 4-byte aligned).
static size_t putNlMsg(char* out, uint16_t type, size_t payloadLen) {
    auto* nh = reinterpret_cast<struct nlmsghdr*>(out);
    std::memset(out, 0, NLMSG_SPACE(payloadLen));
    nh->nlmsg_len = NLMSG_LENGTH(payloadLen);
    nh->nlmsg_type = type;
    return NLMSG_SPACE(payloadLen);
}

static void testNetlinkBatchWantsRejoin() {
    alignas(4) char buf[512];

    TEST("batchWantsRejoin — RTM_NEWADDR triggers a rejoin");
    size_t len = putNlMsg(buf, RTM_NEWADDR, sizeof(struct ifaddrmsg));
    EXPECT(netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — RTM_DELADDR triggers a rejoin");
    len = putNlMsg(buf, RTM_DELADDR, sizeof(struct ifaddrmsg));
    EXPECT(netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — RTM_NEWLINK triggers a rejoin");
    len = putNlMsg(buf, RTM_NEWLINK, sizeof(struct ifinfomsg));
    EXPECT(netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — RTM_DELLINK triggers a rejoin");
    len = putNlMsg(buf, RTM_DELLINK, sizeof(struct ifinfomsg));
    EXPECT(netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — unrelated message type is ignored");
    len = putNlMsg(buf, RTM_NEWROUTE, sizeof(struct rtmsg));
    EXPECT(!netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — relevant message later in a batch is found");
    len = putNlMsg(buf, RTM_NEWROUTE, sizeof(struct rtmsg));
    len += putNlMsg(buf + len, RTM_NEWADDR, sizeof(struct ifaddrmsg));
    EXPECT(netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — NLMSG_DONE stops the scan");
    len = putNlMsg(buf, NLMSG_DONE, 0);
    len += putNlMsg(buf + len, RTM_NEWADDR, sizeof(struct ifaddrmsg));
    EXPECT(!netwatch::batchWantsRejoin(buf, len));

    TEST("batchWantsRejoin — empty buffer is ignored");
    EXPECT(!netwatch::batchWantsRejoin(buf, 0));

    TEST("batchWantsRejoin — null buffer is ignored");
    EXPECT(!netwatch::batchWantsRejoin(nullptr, 64));

    TEST("batchWantsRejoin — truncated header is ignored");
    len = putNlMsg(buf, RTM_NEWADDR, sizeof(struct ifaddrmsg));
    EXPECT(!netwatch::batchWantsRejoin(buf, sizeof(struct nlmsghdr) - 1));

    TEST("batchWantsRejoin — nlmsg_len overrunning the buffer is rejected");
    len = putNlMsg(buf, RTM_NEWADDR, sizeof(struct ifaddrmsg));
    auto* nh = reinterpret_cast<struct nlmsghdr*>(buf);
    nh->nlmsg_len = static_cast<uint32_t>(len + 64);
    EXPECT(!netwatch::batchWantsRejoin(buf, len));
}

struct TempSwapDir {
    std::string path;
    std::string src;
    std::string dst;
    TempSwapDir() {
        char tmpl[] = "/tmp/satellite-swap-XXXXXX";
        char* d = mkdtemp(tmpl);
        path = (d != nullptr) ? d : "";
        src = path + "/new";
        dst = path + "/current";
    }
    ~TempSwapDir() {
        if (!path.empty()) removeTree(path);
    }
};

static void writeText(const std::string& p, const std::string& text) {
    std::ofstream f(p);
    f << text;
}

// Empty when the script could not be written whole and made executable; the
// callers assert on that rather than running a half-written helper.
static std::string writeHelperScript(const std::string& script) {
    char tmpl[] = "/tmp/satellite-helper-XXXXXX.sh";
    int fd = mkstemps(tmpl, 3);
    if (fd < 0) return "";
    const ssize_t n = write(fd, script.data(), script.size());
    const bool written = n >= 0 && static_cast<size_t>(n) == script.size();
    const bool executable = fchmod(fd, 0700) == 0;
    close(fd);
    if (written && executable) return tmpl;
    unlink(tmpl);
    return "";
}

static void testSwapScriptSparesLiveProcess() {
    TEST("swap script leaves the binary alone while the process is still alive");
    TempSwapDir dir;
    writeText(dir.src, "#!/bin/sh\nexit 0\n");
    writeText(dir.dst, "old\n");

    const std::string helper =
        writeHelperScript(satellite::update::buildSwapScript(getpid(), dir.src, dir.dst, 2));
    EXPECT(!helper.empty());
    if (helper.empty()) return;
    const int rc = runBash(helper);

    EXPECT(rc != 0);
    EXPECT(slurp(dir.dst) == "old\n");
    EXPECT(!fileExists(dir.dst + ".old"));
    EXPECT(fileExists(dir.src));
    EXPECT(!fileExists(helper));
}

static void testSwapScriptInstallsAfterProcessExits() {
    TempSwapDir dir;
    writeText(dir.src, "#!/bin/sh\nexit 0\n");
    writeText(dir.dst, "old\n");

    const pid_t child = fork();
    if (child == 0) { _exit(0); }

    TEST("swap script installs the new binary once the process has exited");
    if (child < 0) {
        EXPECT(false);
        return;
    }
    int status = 0;
    waitpid(child, &status, 0);

    const std::string helper =
        writeHelperScript(satellite::update::buildSwapScript(child, dir.src, dir.dst, 2));
    EXPECT(!helper.empty());
    if (helper.empty()) return;
    const int rc = runBash(helper);

    EXPECT(rc == 0);
    EXPECT(slurp(dir.dst) == "#!/bin/sh\nexit 0\n");
    EXPECT(slurp(dir.dst + ".old") == "old\n");
    EXPECT(!fileExists(dir.src));
    EXPECT(!fileExists(helper));
}

static void testXdgRelativeValuesAreIgnored() {
    TempXdg tmp;
    const std::string home = tmp.path + "/home";
    EXPECT(mkdir(home.c_str(), 0700) == 0);
    XdgEnv env(home);
    setenv("XDG_CONFIG_HOME", "relative-config", 1);
    setenv("XDG_CACHE_HOME", "relative-cache", 1);
    setenv("XDG_STATE_HOME", "relative-state", 1);

    TEST("XDG_CONFIG_HOME: a relative value is ignored for the config");
    EXPECT_EQ(configPath(), home + "/.config/satellite/config.json");

    TEST("XDG_CONFIG_HOME: a relative value is ignored for the autostart entry");
    setAutoStart(true);
    EXPECT(fileExists(home + "/.config/autostart/satellite.desktop"));
    setAutoStart(false);

    TEST("XDG_CACHE_HOME: a relative value is ignored for downloaded updates");
    EXPECT_EQ(updateDownloadDir(), home + "/.cache/satellite/updates");

    TEST("XDG_STATE_HOME: a relative value is ignored for the log");
    EXPECT_EQ(lifecycle::logDir(), home + "/.local/state/satellite/logs");

    TEST("XDG_CACHE_HOME: an absolute value is the base for downloaded updates");
    setenv("XDG_CACHE_HOME", (tmp.path + "/cache").c_str(), 1);
    EXPECT_EQ(updateDownloadDir(), tmp.path + "/cache/satellite/updates");
}

static void testXdgCreatedDirsAreOwnerOnly() {
    TempXdg tmp;
    XdgEnv env(tmp.path);
    const std::string config = tmp.path + "/made/config";
    setenv("XDG_CONFIG_HOME", config.c_str(), 1);
    setenv("XDG_CACHE_HOME", (tmp.path + "/cache").c_str(), 1);
    setenv("XDG_STATE_HOME", (tmp.path + "/state").c_str(), 1);

    TEST("XDG_CONFIG_HOME: a base Satellite creates, and its parents, are 0700");
    configPath();
    EXPECT_EQ(modeOf(tmp.path + "/made"), 0700U);
    EXPECT_EQ(modeOf(config), 0700U);
    EXPECT_EQ(modeOf(config + "/satellite"), 0700U);

    TEST("XDG_CONFIG_HOME: the autostart directory Satellite creates is 0700");
    setAutoStart(true);
    EXPECT_EQ(modeOf(config + "/autostart"), 0700U);
    setAutoStart(false);

    TEST("XDG_CACHE_HOME: the update directories Satellite creates are 0700");
    updateDownloadDir();
    EXPECT_EQ(modeOf(tmp.path + "/cache"), 0700U);
    EXPECT_EQ(modeOf(tmp.path + "/cache/satellite"), 0700U);
    EXPECT_EQ(modeOf(tmp.path + "/cache/satellite/updates"), 0700U);

    TEST("XDG_STATE_HOME: the log directories Satellite creates are 0700");
    lifecycle::logDir();
    EXPECT_EQ(modeOf(tmp.path + "/state"), 0700U);
    EXPECT_EQ(modeOf(tmp.path + "/state/satellite/logs"), 0700U);

    TEST("saveConfig: config.json, which holds the pairing keys, is owner-only");
    EXPECT(saveConfig(Config{}));
    EXPECT_EQ(modeOf(configPath()), 0600U);
}

static void testXdgExistingDirKeepsItsMode() {
    TempXdg tmp;
    XdgEnv env(tmp.path);
    const std::string wide = tmp.path + "/wide";
    EXPECT(mkdir(wide.c_str(), 0700) == 0);
    EXPECT(chmod(wide.c_str(), 0755) == 0);
    setenv("XDG_CONFIG_HOME", wide.c_str(), 1);

    TEST("XDG_CONFIG_HOME: an existing base keeps its mode");
    configPath();
    EXPECT_EQ(modeOf(wide), 0755U);
    EXPECT_EQ(modeOf(wide + "/satellite"), 0700U);
}

static void testNarrowPrivateFiles() {
    TempXdg tmp;
    private_files_cases::run(tmp.path);
}

int main() {
    return satellite::test::runMain("test_linux_platform", [] {
        std::cout << "Running Linux platform tests...\n\n";

        testConfigEscapingRoundTrip();
        testConfigPath();
        testConfigDirOverride();
        testAtomicWriteFile();
        testAtomicWriteFileWhereNothingIsTaken();
        testNarrowPrivateFiles();
        testConfigRoundTrip();
        testDiscoveryBroadcastConfig();
        testLoadConfigMissingFile();
        testAutoStartEnable();
        testAutoStartAppImageAndQuoting();
        testAutoStartDisable();
        testAutoStartIdempotent();
        testGetExeDir();
        testGetCurrentDate();
        testFileLoggerFlush();
        testLogDirDefault();
        testXdgRelativeValuesAreIgnored();
        testXdgCreatedDirsAreOwnerOnly();
        testXdgExistingDirKeepsItsMode();
        testSubmitBatteryWritesProxyFile();
        testSubmitBatteryUnknownLevel();
        testSetLightbarCallbackWritesProxyFile();
        testProxyDirIgnoresTheEnvironment();
        testProxyRefusesASymlinkedBase();
        testProxyRefusesAWritableBase();
        testProxyRefusesASymlinkedControllerDir();
        testProxyRefusesASymlinkedFile();
        testNetlinkBatchWantsRejoin();
        testSwapScriptSparesLiveProcess();
        testSwapScriptInstallsAfterProcessExits();
    });
}
