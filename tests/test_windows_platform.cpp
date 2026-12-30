// SPDX-License-Identifier: LGPL-3.0-or-later
// The tests that save settings do it in a config directory and an HKCU of their
// own, so a Satellite installed on the machine that runs them keeps its config
// and its autostart entry.
#include "../src/platform/windows/config.h"
#include "../src/platform/windows/ui_access.h"
#include "../src/platform/windows/install_defaults_registry.h"
#include "../src/platform/windows/crypto.h"
#include "../src/net/sha256_util.h"
#include "../src/net/pairing_keys.h"
#include "../src/net/tls.h"
#include "../src/platform/windows/autostart_rule.h"
#include "../src/platform/windows/tray_menu.h"
#include "../src/platform/windows/pair_uri.h"
#include "../src/platform/windows/installer_launch_error.h"
#include "../src/platform/windows/update_toast.h"
#include "../src/platform/windows/pointer_inject.h"
#include "../src/platform/windows/app_lifecycle.h"
#include "../src/platform/windows/win_registry.h"
#include "../src/core/log_rotation.h"
#include "../src/core/update_service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "test_util.h"

// HKEY_CURRENT_USER, for this process and one test, as an empty key of this run's own.
struct ScratchUserRegistry {
    const std::wstring subkey =
        L"Software\\TinkerNorth\\Satellite\\TestUser-" + std::to_wstring(GetCurrentProcessId());
    HKEY key = nullptr;
    bool ready = false;
    ScratchUserRegistry() {
        ready = RegCreateKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS,
                                nullptr, &key, nullptr) == ERROR_SUCCESS &&
                RegOverridePredefKey(HKEY_CURRENT_USER, key) == ERROR_SUCCESS;
        EXPECT(ready);
    }
    ~ScratchUserRegistry() {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegCloseKey(key);
        const bool removed = RegDeleteTreeW(HKEY_CURRENT_USER, subkey.c_str()) == ERROR_SUCCESS;
        EXPECT(removed);
    }
    ScratchUserRegistry(const ScratchUserRegistry&) = delete;
    ScratchUserRegistry& operator=(const ScratchUserRegistry&) = delete;
};

// The directory configPath() names, for one test: a new one of this run's own.
struct ScratchConfigDir {
    const std::filesystem::path path;
    const bool ready;
    explicit ScratchConfigDir(const std::wstring& name = L"satellite-test-config-")
        : path(std::filesystem::temp_directory_path() /
               (name + std::to_wstring(GetCurrentProcessId()))),
          ready(SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", path.c_str()) != 0) {
        EXPECT(ready);
    }
    ~ScratchConfigDir() {
        SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", nullptr);
        satellite::test::removeTestDir(path);
    }
    ScratchConfigDir(const ScratchConfigDir&) = delete;
    ScratchConfigDir& operator=(const ScratchConfigDir&) = delete;
};

static bool fileExists(const std::string& p) {
    DWORD attrs = GetFileAttributesA(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U);
}

// Config (de)serialization moved to nlohmann/json (core/config_json.h); the
// JSON library is unit-tested by test_json. What this suite must still pin is
// that special characters in persisted strings survive a save/load round-trip
// through the public config API.
static void testConfigEscapingRoundTrip() {
    const ScratchConfigDir dir;
    if (!dir.ready) return;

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
    TEST("configPath: lives under satellite\\config.json");
    std::string p = configPath();
    EXPECT(p.find("\\satellite\\config.json") != std::string::npos);
}

static void testConfigDirOverride() {
    wchar_t temp[MAX_PATH];
    const DWORD tempLen = GetTempPathW(MAX_PATH, temp);
    const std::wstring dir = std::wstring(temp, tempLen) + L"satellite-config-override-test";
    SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", dir.c_str());
    const std::string p = configPath();
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    SetEnvironmentVariableW(L"SATELLITE_CONFIG_DIR", nullptr);
    RemoveDirectoryW(dir.c_str());

    const std::string tail = "\\satellite-config-override-test\\config.json";
    TEST("configPath: SATELLITE_CONFIG_DIR names the directory");
    EXPECT(p.size() > tail.size() && p.compare(p.size() - tail.size(), tail.size(), tail) == 0);
    TEST("configPath: creates the named directory");
    EXPECT(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    TEST("configPath: back under satellite\\config.json once the variable is gone");
    EXPECT(configPath().find("\\satellite\\config.json") != std::string::npos);
}

static void testLogRotationPreservesPreviousFiles() {
    TEST("rotateLogFile: creates .1.log and .2.log without overwriting .1.log");
    const auto dir = std::filesystem::temp_directory_path() /
                     ("sat_rot_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const auto log = dir / "satellite-20260101.log";
    { std::ofstream(log) << "first"; }
    EXPECT(satellite::rotateLogFile(log));
    { std::ofstream(log) << "second"; }
    EXPECT(satellite::rotateLogFile(log));
    std::string one, two;
    {
        std::ifstream f(dir / "satellite-20260101.1.log");
        std::getline(f, one);
    }
    {
        std::ifstream f(dir / "satellite-20260101.2.log");
        std::getline(f, two);
    }
    EXPECT_EQ(one, std::string("first"));
    EXPECT_EQ(two, std::string("second"));
    std::filesystem::remove_all(dir, ec);
}

static void testConfigRoundTrip() {
    const ScratchConfigDir dir;
    if (!dir.ready) return;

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
    const ScratchConfigDir dir;
    if (!dir.ready) return;

    {
        Config out;
        out.discoveryBroadcastEnabled = true;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips true");
        EXPECT_EQ(in.discoveryBroadcastEnabled, true);
    }
    {
        Config out;
        out.discoveryBroadcastEnabled = false;
        saveConfig(out);
        Config in = loadConfig();
        TEST("loadConfig: discoveryBroadcastEnabled round-trips false");
        EXPECT_EQ(in.discoveryBroadcastEnabled, false);
    }
    {
        // A config JSON with no discoveryBroadcastEnabled key (pre-1.6 shape).
        std::ofstream f(configPath(), std::ios::binary);
        f << "{\r\n  \"udpPort\": 9876,\r\n  \"pairedDevices\": []\r\n}\r\n";
        f.close();
        Config in = loadConfig();
        TEST("loadConfig: absent discoveryBroadcastEnabled key defaults to true");
        EXPECT_EQ(in.discoveryBroadcastEnabled, true);

        TEST("loadConfig: absent networkInterface/allowPublicNetwork keep defaults");
        EXPECT_EQ(in.networkInterface, std::string(""));
        EXPECT_EQ(in.allowPublicNetwork, false);
    }
}

static void testAutoStartEnable() {
    const ScratchUserRegistry user;
    if (!user.ready) return;

    TEST("getAutoStart: false on a clean profile");
    EXPECT_EQ(getAutoStart(), false);

    setAutoStart(true);

    TEST("getAutoStart: true after enable");
    EXPECT_EQ(getAutoStart(), true);
}

static void testAutoStartDisable() {
    const ScratchUserRegistry user;
    if (!user.ready) return;
    setAutoStart(true);
    EXPECT_EQ(getAutoStart(), true);

    setAutoStart(false);

    TEST("getAutoStart: false after disable");
    EXPECT_EQ(getAutoStart(), false);
}

static void testAutoStartIdempotent() {
    const ScratchUserRegistry user;
    if (!user.ready) return;

    TEST("setAutoStart(false): no-op when not previously enabled");
    setAutoStart(false);
    EXPECT_EQ(getAutoStart(), false);

    TEST("setAutoStart(true) twice: still enabled");
    setAutoStart(true);
    setAutoStart(true);
    EXPECT_EQ(getAutoStart(), true);
}

static const wchar_t* const RUN_SUBKEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";

// The Run entry as a writer that miscounts leaves it: the command, its end, and one byte more.
static bool writeOddRunEntry(const std::wstring& command) {
    std::vector<BYTE> bytes((command.size() + 1) * sizeof(wchar_t) + 1, BYTE{'Z'});
    std::memcpy(bytes.data(), command.c_str(), bytes.size() - 1);
    return RegSetKeyValueW(HKEY_CURRENT_USER, RUN_SUBKEY, L"Satellite", REG_SZ, bytes.data(),
                           static_cast<DWORD>(bytes.size())) == ERROR_SUCCESS;
}

static void testAutoStartEntryOfAnOddByteCount() {
    const ScratchUserRegistry user;
    if (!user.ready) return;

    TEST("getAutoStart: an entry with an odd byte behind its end is still this exe's");
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    EXPECT(writeOddRunEntry(L"\"" + std::wstring(self) + L"\""));
    EXPECT(getAutoStart());

    TEST("reconcileAutoStart: another exe's entry with an odd byte behind its end is left alone");
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    const std::wstring other = L"\"" + std::wstring(system) + L"\\cmd.exe\"";
    EXPECT(writeOddRunEntry(other));
    Config cfg;
    cfg.autoStart = true;
    g_configStore = std::make_unique<ConfigStore>(cfg, nullptr);
    lifecycle::reconcileAutoStart();
    g_configStore.reset();
    EXPECT(satellite::win::registryString(HKEY_CURRENT_USER, RUN_SUBKEY, L"Satellite") == other);
}

static void testRegistryStringThatExpandsToLess() {
    const ScratchUserRegistry user;
    if (!user.ready) return;
    const wchar_t path[] = L"%SATELLITE_TEST_GAMES%\\game";
    RegSetKeyValueW(HKEY_CURRENT_USER, L"App", L"path", REG_EXPAND_SZ, path, sizeof(path));
    SetEnvironmentVariableW(L"SATELLITE_TEST_GAMES", L"D:");

    TEST("registryString: a value that expands to less than it was ends where the expansion does");
    EXPECT(satellite::win::registryString(HKEY_CURRENT_USER, L"App", L"path",
                                          RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ) == L"D:\\game");
    SetEnvironmentVariableW(L"SATELLITE_TEST_GAMES", nullptr);
}

static void testGetExeDir() {
    TEST("getExeDir: returns a non-empty path");
    std::string d = getExeDir();
    EXPECT(!d.empty());

    TEST("getExeDir: directory exists");
    if (!d.empty() && d != ".") {
        DWORD attrs = GetFileAttributesA(d.c_str());
        EXPECT(attrs != INVALID_FILE_ATTRIBUTES);
        EXPECT((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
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

static void testPointerRefusalMessage() {
    TEST("pointerRefusalMessage: counts, error code and the foreground owner");
    const std::string denied = pointerRefusalMessage(3, 0, 5, "steam.exe (pid 42) titled 'Steam'");
    EXPECT(denied.find("injected 0 of 3") != std::string::npos);
    EXPECT(denied.find("Win32 error 5") != std::string::npos);
    EXPECT(denied.find("higher privileges") != std::string::npos);
    EXPECT(denied.find("foreground window: steam.exe (pid 42) titled 'Steam'") !=
           std::string::npos);

    TEST(
        "pointerRefusalMessage: other errors carry no privilege hint; an unknown owner is omitted");
    const std::string other = pointerRefusalMessage(1, 0, 87, "");
    EXPECT(other.find("Win32 error 87") != std::string::npos);
    EXPECT(other.find("privileges") == std::string::npos);
    EXPECT(other.find("foreground window") == std::string::npos);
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

    TEST("sha256hex: empty-string vector");
    EXPECT_EQ(sha256hex(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
}

// The session-crypto interop vectors (HKDF, HMAC proof, AEAD bindings) live in
// tests/test_session_crypto.cpp, which runs on every CI lane. This suite keeps
// only the Windows-specific surfaces.

static std::string readFileBytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void testAtomicWriteFile() {
    char tmpDir[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, tmpDir);
    std::string base = (n > 0 && n < MAX_PATH) ? std::string(tmpDir, n) : std::string();
    std::string path = base + "satellite_atomic_test.json";
    std::string tmpPath = path + ".tmp";
    DeleteFileA(path.c_str());
    DeleteFileA(tmpPath.c_str());

    TEST("atomicWriteFile: writes the exact bytes");
    EXPECT(atomicWriteFile(path, "hello world"));
    EXPECT(fileExists(path));
    EXPECT_EQ(readFileBytes(path), std::string("hello world"));

    TEST("atomicWriteFile: leaves no .tmp behind");
    EXPECT(!fileExists(tmpPath));

    TEST("atomicWriteFile: replaces existing content");
    EXPECT(atomicWriteFile(path, "second write, shorter-then-longer payload"));
    EXPECT_EQ(readFileBytes(path), std::string("second write, shorter-then-longer payload"));
    EXPECT(!fileExists(tmpPath));

    TEST("atomicWriteFile: preserves embedded NULs and newlines");
    std::string payload("a\0b\r\nc", 6);
    EXPECT(atomicWriteFile(path, payload));
    EXPECT_EQ(readFileBytes(path), payload);

    TEST("atomicWriteFile: handles empty content");
    EXPECT(atomicWriteFile(path, ""));
    EXPECT(fileExists(path));
    EXPECT_EQ(readFileBytes(path), std::string(""));

    DeleteFileA(path.c_str());
    DeleteFileA(tmpPath.c_str());

    TEST("H2: sha256OfFile hashes non-ASCII UTF-16 Windows paths cleanly");
    const std::filesystem::path unicodeFile =
        std::filesystem::temp_directory_path() / L"satellite_sha256_Jos\u00e9_\u65e5\u672c.bin";
    {
        std::ofstream out(unicodeFile, std::ios::binary | std::ios::trunc);
        out.write("ota-payload", 11);
    }
    std::string fileHex, fileErr;
    EXPECT(satellite::net::sha256OfFile(unicodeFile, fileHex, fileErr));
    EXPECT_EQ(fileHex, satellite::net::sha256Hex("ota-payload"));
    std::error_code ec;
    std::filesystem::remove(unicodeFile, ec);
}

static void testServerCertUnderANameTheCodePageLacks() {
    const ScratchConfigDir dir(L"satellite-test-tls-Jos\u00e9-\u65e5\u672c-");
    if (!dir.ready) return;

    TEST("ensureServerCert: the pair is made beside the config, whatever letters the path has");
    std::string certPath, keyPath;
    EXPECT(ensureServerCert(certPath, keyPath));
    std::error_code ec;
    EXPECT(std::filesystem::is_regular_file(dir.path / "server-cert.pem", ec));
    EXPECT(std::filesystem::is_regular_file(dir.path / "server-key.pem", ec));
    const std::string fingerprint = serverCertSha256Hex();
    EXPECT_EQ(fingerprint.size(), size_t{64});

    TEST("ensureServerCert: the next start finds that pair instead of making another");
    EXPECT(ensureServerCert(certPath, keyPath));
    EXPECT_EQ(serverCertSha256Hex(), fingerprint);
}

static void testResolvePairingSharedKey() {
    uint8_t serverPk[32], serverSk[32];
    generateKeyPair(serverPk, serverSk);

    uint8_t clientPk[32], clientSk[32];
    generateKeyPair(clientPk, clientSk);
    std::string clientPkHex = hexEncode(clientPk, 32);

    TEST("resolvePairingSharedKey: valid client key derives an ECDH key");
    std::string k1;
    PairingKeyOutcome o1 = resolvePairingSharedKey(clientPkHex, serverPk, serverSk, k1);
    EXPECT(o1 == PairingKeyOutcome::Derived);
    EXPECT_EQ(k1.size(), size_t{64});

    TEST("resolvePairingSharedKey: derivation is deterministic for fixed inputs");
    std::string k1b;
    PairingKeyOutcome o1b = resolvePairingSharedKey(clientPkHex, serverPk, serverSk, k1b);
    EXPECT(o1b == PairingKeyOutcome::Derived);
    EXPECT_EQ(k1, k1b);

    TEST("resolvePairingSharedKey: empty client key mints a random key");
    std::string k2;
    PairingKeyOutcome o2 = resolvePairingSharedKey("", serverPk, serverSk, k2);
    EXPECT(o2 == PairingKeyOutcome::Random);
    EXPECT_EQ(k2.size(), size_t{64});

    TEST("resolvePairingSharedKey: random keys differ across calls");
    std::string k2b;
    resolvePairingSharedKey("", serverPk, serverSk, k2b);
    EXPECT(k2 != k2b);

    TEST("resolvePairingSharedKey: malformed hex is rejected, not silently randomized");
    std::string k3 = "sentinel";
    PairingKeyOutcome o3 = resolvePairingSharedKey("zzzz", serverPk, serverSk, k3);
    EXPECT(o3 == PairingKeyOutcome::InvalidClientKey);
    EXPECT(k3.empty());

    TEST("resolvePairingSharedKey: wrong-length client key is rejected");
    std::string k4;
    PairingKeyOutcome o4 = resolvePairingSharedKey("abcd", serverPk, serverSk, k4);
    EXPECT(o4 == PairingKeyOutcome::InvalidClientKey);
    EXPECT(k4.empty());

    TEST("resolvePairingSharedKey: low-order (all-zero) client key is rejected");
    std::string allZero(64, '0');
    std::string k5 = "sentinel";
    PairingKeyOutcome o5 = resolvePairingSharedKey(allZero, serverPk, serverSk, k5);
    EXPECT(o5 == PairingKeyOutcome::InvalidClientKey);
    EXPECT(k5.empty());
}

static void testRunEntryRule() {
    TEST("runEntryNeedsWrite: an absent entry is written");
    EXPECT(lifecycle::runEntryNeedsWrite("", "C:\\a\\satellite.exe", false));

    TEST("runEntryNeedsWrite: an entry already pointing at this exe is rewritten, whatever "
         "its quoting or case");
    EXPECT(lifecycle::runEntryNeedsWrite("\"C:\\A\\SATELLITE.EXE\"", "C:\\a\\satellite.exe", true));
    EXPECT(lifecycle::runEntryNeedsWrite("C:\\a\\satellite.exe", "C:\\a\\satellite.exe", true));

    TEST("runEntryNeedsWrite: another exe that still exists is left alone");
    EXPECT(!lifecycle::runEntryNeedsWrite("\"C:\\other\\satellite.exe\"", "C:\\a\\satellite.exe",
                                          true));

    TEST("runEntryNeedsWrite: another exe that is gone is replaced");
    EXPECT(lifecycle::runEntryNeedsWrite("\"C:\\gone\\satellite.exe\"", "C:\\a\\satellite.exe",
                                         false));

    TEST("stripQuotes: only a matched pair comes off");
    EXPECT(lifecycle::stripQuotes("\"x\"") == "x");
    EXPECT(lifecycle::stripQuotes("\"x") == "\"x");
    EXPECT(lifecycle::stripQuotes("x") == "x");
    EXPECT(lifecycle::stripQuotes("\"") == "\"");
}

// Named outside EXPECT: MinGW builds MF_GRAYED by
// token pasting, which clang-tidy reads as a literal in no file.
constexpr UINT GRAYED = MF_GRAYED;

static void testUpdateMenuItem() {
    using satellite::tray::updateMenuItemFor;

    TEST("update menu: a downloaded release installs, named");
    const auto downloaded = updateMenuItemFor(UpdateState::Downloaded, true, L"2.2.0");
    EXPECT(downloaded.id == IDM_INSTALL_UPDATE);
    EXPECT(downloaded.label == L"Install Update 2.2.0");
    EXPECT((downloaded.flags & GRAYED) == 0);

    TEST("update menu: an available release downloads, named");
    const auto available = updateMenuItemFor(UpdateState::UpdateAvailable, true, L"2.2.0");
    EXPECT(available.id == IDM_INSTALL_UPDATE);
    EXPECT(available.label == L"Download Update 2.2.0...");

    TEST("update menu: UpdateAvailable without an asset to offer falls back to a check");
    EXPECT(updateMenuItemFor(UpdateState::UpdateAvailable, false, L"").id == IDM_CHECK_UPDATES);

    TEST("update menu: a download, a verify or a check in flight is greyed");
    for (const UpdateState st :
         {UpdateState::Downloading, UpdateState::Verifying, UpdateState::Checking}) {
        const auto busy = updateMenuItemFor(st, false, L"");
        EXPECT(busy.id == IDM_CHECK_UPDATES && (busy.flags & GRAYED) != 0);
    }

    TEST("update menu: idle offers a live check");
    const auto idle = updateMenuItemFor(UpdateState::Idle, false, L"");
    EXPECT(idle.id == IDM_CHECK_UPDATES);
    EXPECT((idle.flags & GRAYED) == 0);
    EXPECT(idle.label == L"Check for Updates...");
}

static std::string narrow(const std::wstring& w) {
    const int size = static_cast<int>(w.size());
    std::string out(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, w.data(), size, nullptr, 0,
                                                            nullptr, nullptr)),
                    '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), size, out.data(), static_cast<int>(out.size()),
                        nullptr, nullptr);
    return out;
}

// Every item of a menu with its command, a line each: "-" before one that cannot be chosen,
// "*" before a ticked one.
static std::wstring readMenu(HMENU menu) {
    std::wstring out;
    for (int i = 0; i < GetMenuItemCount(menu); i++) {
        const UINT at = static_cast<UINT>(i);
        std::wstring label(static_cast<size_t>(GetMenuStringW(menu, at, nullptr, 0, MF_BYPOSITION)),
                           L'\0');
        GetMenuStringW(menu, at, label.data(), static_cast<int>(label.size()) + 1, MF_BYPOSITION);
        const UINT state = GetMenuState(menu, at, MF_BYPOSITION);
        if ((state & GRAYED) != 0) out += L'-';
        if ((state & MF_CHECKED) != 0) out += L'*';
        out += label + L" " + std::to_wstring(GetMenuItemID(menu, i)) + L"\n";
    }
    return out;
}

static void testScreenItems() {
    using satellite::tray::appendScreenItems;
    using satellite::tray::appendScreenSwitch;
    const auto expect = [](HMENU menu, const std::wstring& wanted) {
        const std::wstring seen = readMenu(menu);
        EXPECT_TELLING(seen == wanted, narrow(seen));
        DestroyMenu(menu);
    };

    TEST("the tray's sign: a row for each place, that cannot be chosen, and one item to stop it");
    HMENU menu = CreatePopupMenu();
    appendScreenItems(menu, {"Screen on Living room TV", "Sound on Pixel 9"},
                      "Stop showing the screen");
    expect(menu, L"-Screen on Living room TV 0\n-Sound on Pixel 9 0\n"
                 L"Stop showing the screen 1012\n");

    TEST("the tray's sign: nothing is on, and the menu has nothing of it");
    menu = CreatePopupMenu();
    appendScreenItems(menu, {}, "");
    expect(menu, L"");

    TEST("the tray's sign: an ampersand in a name is one on the screen, and other letters stand");
    menu = CreatePopupMenu();
    appendScreenItems(menu, {"Sound on Tom & J\xC3\xBCrgen"}, "");
    expect(menu, L"-Sound on Tom && J\u00FCrgen 0\n"); // as AppendMenuW has it: two are one drawn

    TEST("the switch: ticked when it is on, and greyed where the screen cannot be shown");
    menu = CreatePopupMenu();
    appendScreenSwitch(menu, "Allow screen and sound", true, true);
    appendScreenSwitch(menu, "Allow screen and sound", true, false);
    appendScreenSwitch(menu, "Allow screen and sound", false, false);
    expect(menu, L"*Allow screen and sound 1011\nAllow screen and sound 1011\n"
                 L"-Allow screen and sound 1011\n");
}

static void testSystemLanguages() {
    TEST("the languages Windows speaks are named as the web UI's files are: \"de\", \"pt-BR\"");
    std::string all;
    bool named = true;
    for (const std::string& language : systemLanguages()) {
        const size_t primary =
            language.find('-') == std::string::npos ? language.size() : language.find('-');
        named = named && (primary == 2 || primary == 3);
        all += language + " ";
    }
    EXPECT_TELLING(named && !all.empty(), "GetUserPreferredUILanguages said: " << all);
}

static void testInstallerLaunchError() {
    using satellite::updater::installerLaunchError;

    TEST("installer launch: a declined UAC prompt (GLE 1223) says the permission was declined");
    EXPECT_EQ(installerLaunchError(1223),
              std::string("The installer needs administrator permission, and the request was "
                          "declined."));

    TEST("installer launch: any other ShellExecuteEx failure keeps its error code");
    EXPECT_EQ(installerLaunchError(2), std::string("ShellExecuteEx failed (GLE=2)"));
}

static UpdateStatusSnapshot updateAt(UpdateState state) {
    UpdateStatusSnapshot snap;
    snap.state = state;
    snap.info.version = "2.2.0";
    snap.info.available = state != UpdateState::Idle && state != UpdateState::UpToDate;
    return snap;
}

static UpdateStatusSnapshot dismissedAt(UpdateState state) {
    UpdateStatusSnapshot snap = updateAt(state);
    snap.dismissed = true;
    return snap;
}

static std::string toastPattern(const std::vector<UpdateStatusSnapshot>& broadcasts) {
    satellite::tray::UpdateToastState toastState;
    std::string pattern;
    for (const UpdateStatusSnapshot& snap : broadcasts) {
        pattern += satellite::tray::updateToastDue(toastState, snap) ? '!' : '.';
    }
    return pattern;
}

struct ToastCase {
    const char* label;
    std::vector<UpdateStatusSnapshot> broadcasts;
    const char* pattern;
};

static void testUpdateToast() {
    const UpdateStatusSnapshot offered = updateAt(UpdateState::UpdateAvailable);
    const UpdateStatusSnapshot offeredDismissed = dismissedAt(UpdateState::UpdateAvailable);
    const UpdateStatusSnapshot checking = updateAt(UpdateState::Checking);
    const UpdateStatusSnapshot downloading = updateAt(UpdateState::Downloading);
    const ToastCase cases[] = {
        {"update toast: an offer toasts once, however often it is broadcast again",
         {offered, offered, checking, offered},
         "!..."},
        {"update toast: remind me later, then Download and Cancel, stays quiet",
         {offered, offeredDismissed, downloading, downloading, offered},
         "!...."},
        {"update toast: remind me later, then the next check that finds the update toasts once",
         {offered, offeredDismissed, checking, offered, offered},
         "!..!."},
        {"update toast: a failed check after remind me later stays quiet through a cancelled "
         "download, and the check after it reminds",
         {offered, offeredDismissed, checking, offeredDismissed, downloading, offered, checking,
          offered},
         "!......!"},
        {"update toast: Idle and UpToDate re-arm, so the next offer toasts",
         {offered, updateAt(UpdateState::Idle), offered, updateAt(UpdateState::UpToDate), offered},
         "!.!.!"},
        {"update toast: a staged, a failed or a dismissed update never toasts",
         {updateAt(UpdateState::Downloaded), updateAt(UpdateState::Error), offeredDismissed,
          dismissedAt(UpdateState::Downloaded)},
         "...."},
    };
    for (const ToastCase& toastCase : cases) {
        TEST(toastCase.label);
        EXPECT_EQ(toastPattern(toastCase.broadcasts), std::string(toastCase.pattern));
    }
}

struct ToastProbeUpdater : IUpdaterPort {
    std::atomic<bool> downloading{false};
    bool fetchLatestRelease(const std::string& channel, const std::string&, UpdateInfo& out,
                            std::string&) override {
        out.version = "99.0.0";
        out.channel = channel;
        out.assetName = "SatelliteSetup-99.0.0.exe";
        out.assetSize = 1024;
        return true;
    }
    bool downloadArtifact(const UpdateInfo&, const std::function<void(uint64_t, uint64_t)>&,
                          const std::atomic<bool>* cancel, std::string&,
                          std::string& outError) override {
        downloading = true;
        for (int i = 0; i < 3000 && cancel != nullptr && !cancel->load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        outError = "cancelled";
        return false;
    }
    bool verifyArtifact(const std::string&, const UpdateInfo&, std::string&) override {
        return true;
    }
    bool applyUpdate(const std::string&, const UpdateInfo&, std::string&) override { return true; }
    std::string platformId() const override { return "windows"; }
};

struct ToastProbeLog : ILogPort {
    void logMsg(LogLevel, const std::string&, const std::string&) override {}
};

struct ToastProbe {
    std::mutex mtx;
    satellite::tray::UpdateToastState toastState;
    int toasts = 0;
};

static void probeToast(ToastProbe& probe, const UpdateStatusSnapshot& snap) {
    std::lock_guard<std::mutex> lk(probe.mtx);
    if (satellite::tray::updateToastDue(probe.toastState, snap)) probe.toasts++;
}

static int toastCount(ToastProbe& probe) {
    std::lock_guard<std::mutex> lk(probe.mtx);
    return probe.toasts;
}

static bool waitForToasts(ToastProbe& probe, int want) {
    for (int i = 0; i < 3000 && toastCount(probe) < want; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return toastCount(probe) >= want;
}

static bool waitForDownloading(const ToastProbeUpdater& updater) {
    for (int i = 0; i < 3000 && !updater.downloading.load(); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return updater.downloading.load();
}

static void cancelThenStop(UpdateService& svc) {
    svc.cancelInFlight();
    svc.stop();
}

static void stopOnly(UpdateService& svc) { svc.stop(); }

struct ToastEnding {
    const char* label;
    void (*end)(UpdateService&);
};

static void testUpdateToastWithTheRealService() {
    const ToastEnding endings[] = {
        {"update toast: with the real service, remind me later then Download and Cancel toasts "
         "once",
         cancelThenStop},
        {"update toast: with the real service, remind me later then a download cancelled by "
         "shutdown toasts once",
         stopOnly},
    };
    for (const ToastEnding& ending : endings) {
        TEST(ending.label);
        ToastProbe probe;
        ToastProbeUpdater updater;
        ToastProbeLog log;
        ConfigStore store(Config{}, nullptr);
        UpdateService svc(updater, log, store);
        svc.setStatusCallback(
            [&probe](const UpdateStatusSnapshot& snap) { probeToast(probe, snap); });
        svc.start();
        svc.requestCheck(true);
        EXPECT(waitForToasts(probe, 1));
        svc.dismiss();
        svc.requestDownload();
        EXPECT(waitForDownloading(updater));
        ending.end(svc);
        EXPECT_EQ(toastCount(probe), 1);
    }
}

static void testUiAccess() {
    using uiaccess::describePointerInjection;
    using uiaccess::integrityLevelName;

    TEST("integrityLevelName: each mandatory level reads by name");
    EXPECT_EQ(integrityLevelName(0x1000), std::string("low"));
    EXPECT_EQ(integrityLevelName(0x2000), std::string("medium"));
    EXPECT_EQ(integrityLevelName(0x2010), std::string("medium with UIAccess"));
    EXPECT_EQ(integrityLevelName(0x2100), std::string("medium plus"));
    EXPECT_EQ(integrityLevelName(0x3000), std::string("high"));
    EXPECT_EQ(integrityLevelName(0x4000), std::string("system"));

    TEST("integrityLevelName: an unknown level reads as hex");
    EXPECT_EQ(integrityLevelName(0x2345), std::string("0x2345"));

    TEST("describePointerInjection: with UIAccess at high integrity, the line names the reach");
    const std::string granted = describePointerInjection(true, 0x3000);
    EXPECT(granted.find("has UIAccess") != std::string::npos);
    EXPECT(granted.find("(integrity level: high)") != std::string::npos);
    EXPECT(granted.find("up to high integrity") != std::string::npos);
    EXPECT(granted.find("does not reach elevated windows") == std::string::npos);
    EXPECT(granted.find("without UIAccess") == std::string::npos);

    TEST("describePointerInjection: with UIAccess below high integrity, the line names the limit");
    const std::string limited = describePointerInjection(true, 0x2010);
    EXPECT(limited.find("has UIAccess") != std::string::npos);
    EXPECT(limited.find("(integrity level: medium with UIAccess)") != std::string::npos);
    EXPECT(limited.find("does not reach elevated windows") != std::string::npos);
    EXPECT(limited.find("up to high integrity") == std::string::npos);
    EXPECT(limited.find("without UIAccess") == std::string::npos);

    TEST("describePointerInjection: without UIAccess, the line names the level and the remedy");
    const std::string denied = describePointerInjection(false, 0x2000);
    EXPECT(denied.find("without UIAccess") != std::string::npos);
    EXPECT(denied.find("(integrity level: medium)") != std::string::npos);
    EXPECT(denied.find("Program Files") != std::string::npos);
    EXPECT(denied.find("has UIAccess") == std::string::npos);

    TEST("tokenHasUiAccess: the test process runs without UIAccess");
    EXPECT(!uiaccess::tokenHasUiAccess());

    TEST("tokenIntegrityRid: the test process reports a named integrity level");
    const DWORD rid = uiaccess::tokenIntegrityRid();
    EXPECT(rid != 0);
    EXPECT(integrityLevelName(rid).rfind("0x", 0) != 0);
}

static void testInstallDefaultsRegistry() {
    const wchar_t* subkey = L"Software\\TinkerNorth\\Satellite\\TestInstallDefaults";
    RegDeleteTreeW(HKEY_CURRENT_USER, subkey);

    TEST("readInstallDefaults: a missing key reads as no stamp, updates on, crash reports off");
    const auto missing = installdefaults::readInstallDefaults(HKEY_CURRENT_USER, subkey);
    EXPECT(missing.stamp.empty());
    EXPECT(missing.autoCheck);
    EXPECT(!missing.crashReporting);

    TEST("readInstallDefaults: the installer's values come back as written");
    HKEY key = nullptr;
    // Windows' status macros are named outside EXPECT: MinGW builds them by
    // token pasting, which clang-tidy reads as a literal in no file.
    const bool created = RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, nullptr, 0, KEY_SET_VALUE,
                                         nullptr, &key, nullptr) == ERROR_SUCCESS;
    EXPECT(created);
    const wchar_t stamp[] = L"20261018123456-42";
    RegSetValueExW(key, L"Stamp", 0, REG_SZ, reinterpret_cast<const BYTE*>(stamp), sizeof(stamp));
    DWORD off = 0;
    DWORD on = 1;
    RegSetValueExW(key, L"AutoCheckUpdates", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&off),
                   sizeof(off));
    RegSetValueExW(key, L"CrashReports", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&on),
                   sizeof(on));
    RegCloseKey(key);
    const auto written = installdefaults::readInstallDefaults(HKEY_CURRENT_USER, subkey);
    EXPECT_EQ(written.stamp, std::string("20261018123456-42"));
    EXPECT(!written.autoCheck);
    EXPECT(written.crashReporting);
    RegDeleteTreeW(HKEY_CURRENT_USER, subkey);
}

struct TempLogDir {
    std::wstring path;
    TempLogDir() {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        path = std::wstring(tmp) + L"satellite-test-logs-" + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(path.c_str(), nullptr);
    }
    ~TempLogDir() {
        for (const auto& f : logFiles()) DeleteFileW(f.c_str());
        RemoveDirectoryW(path.c_str());
    }
    std::vector<std::wstring> logFiles() const {
        std::vector<std::wstring> out;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((path + L"\\*.log").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return out;
        do { out.push_back(path + L"\\" + fd.cFileName); } while (FindNextFileW(h, &fd) != 0);
        FindClose(h);
        return out;
    }
    std::string utf8() const {
        const int n =
            WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, out.data(), n, nullptr, nullptr);
        out.pop_back();
        return out;
    }
};

static std::string readWholeFile(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out;
    char buf[4096];
    DWORD got = 0;
    while ((ReadFile(h, buf, sizeof(buf), &got, nullptr) != 0) && got > 0) out.append(buf, got);
    CloseHandle(h);
    return out;
}

static std::string firstLogFileContent(const TempLogDir& dir) {
    const auto files = dir.logFiles();
    return files.empty() ? std::string() : readWholeFile(files[0]);
}

static void testFileLoggerFlush() {
    TEST("flushFileLog: with no writer running it promises nothing");
    EXPECT(!lifecycle::flushFileLog(10));

    TempLogDir dir;
    const std::wstring stale = dir.path + L"\\satellite-20000101.log";
    std::ofstream(std::filesystem::path(stale)) << "stale\r\n";
    std::error_code aged;
    std::filesystem::last_write_time(
        stale, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8), aged);
    EXPECT(!aged);
    lifecycle::startFileLogger(dir.utf8());
    const std::string first = "flush probe " + std::to_string(GetTickCount64());
    logMsg(LogLevel::INFO, "test", first);

    TEST("flushFileLog: returns once the lines logged before the call are in the file");
    EXPECT(lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs));
    EXPECT_EQ(dir.logFiles().size(), static_cast<size_t>(1));
    const std::string afterFirst = firstLogFileContent(dir);
    EXPECT(afterFirst.find("[INFO ] [test] " + first + "\r\n") != std::string::npos);

    TEST("file logger: a log older than the 7-day retention is deleted when the writer starts");
    EXPECT(GetFileAttributesW(stale.c_str()) == INVALID_FILE_ATTRIBUTES);

    TEST("flushFileLog: a later flush delivers what was logged since the previous one");
    logMsg(LogLevel::WARN, "test", "second probe");
    EXPECT(lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs));
    const std::string afterSecond = firstLogFileContent(dir);
    EXPECT(afterSecond.find("[WARN ] [test] second probe\r\n") != std::string::npos);

    lifecycle::stopFileLogger();
}

static void testPairProtocolUri() {
    using satellite::win::PairUriAction;
    using satellite::win::parsePairProtocolUri;

    TEST("pair_uri: bare open and open/<id> both route to Open");
    const auto bareOpen = parsePairProtocolUri("satellite-pair:open");
    EXPECT(bareOpen.action == PairUriAction::Open);
    EXPECT(bareOpen.deviceId.empty());

    const auto openWithId = parsePairProtocolUri("satellite-pair:open/0123456789abcdef");
    EXPECT(openWithId.action == PairUriAction::Open);
    EXPECT_EQ(openWithId.deviceId, std::string("0123456789abcdef"));

    const auto openSlashes = parsePairProtocolUri("satellite-pair://open/abc123/ \"");
    EXPECT(openSlashes.action == PairUriAction::Open);
    EXPECT_EQ(openSlashes.deviceId, std::string("abc123"));

    TEST("pair_uri: settings opens Settings");
    const auto settings = parsePairProtocolUri("satellite-pair:settings/");
    EXPECT(settings.action == PairUriAction::OpenSettings);
    EXPECT(settings.deviceId.empty());

    TEST("pair_uri: accept, decline, and legacy reject parse deviceId cleanly");
    const auto accept = parsePairProtocolUri("satellite-pair:accept/deadbeef00\r\n");
    EXPECT(accept.action == PairUriAction::Accept);
    EXPECT_EQ(accept.deviceId, std::string("deadbeef00"));

    const auto decline = parsePairProtocolUri("satellite-pair:decline/feedface/");
    EXPECT(decline.action == PairUriAction::Decline);
    EXPECT_EQ(decline.deviceId, std::string("feedface"));

    const auto reject = parsePairProtocolUri("satellite-pair:reject/cafebabe");
    EXPECT(reject.action == PairUriAction::Decline);
    EXPECT_EQ(reject.deviceId, std::string("cafebabe"));

    TEST("pair_uri: malformed schemes, unknown verbs, and missing ids are rejected");
    EXPECT(parsePairProtocolUri("").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("https://example.com").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("satellite-pair:").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("satellite-pair:accept").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("satellite-pair:accept/").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("satellite-pair:decline/").action == PairUriAction::Invalid);
    EXPECT(parsePairProtocolUri("satellite-pair:unknown/deadbeef").action ==
           PairUriAction::Invalid);
}

int main() {
    return satellite::test::runMain("test_windows_platform", []() -> int {
        std::cout << "Running Windows platform tests...\n\n";

        if (!sodiumInit()) {
            std::cerr << "sodium init failed\n";
            return 1;
        }

        testConfigEscapingRoundTrip();
        testConfigPath();
        testConfigDirOverride();
        testLogRotationPreservesPreviousFiles();
        testConfigRoundTrip();
        testAtomicWriteFile();
        testDiscoveryBroadcastConfig();
        testAutoStartEnable();
        testAutoStartDisable();
        testAutoStartIdempotent();
        testAutoStartEntryOfAnOddByteCount();
        testRegistryStringThatExpandsToLess();
        testGetExeDir();
        testGetCurrentDate();
        testHexCodec();
        testPointerRefusalMessage();
        testServerCertUnderANameTheCodePageLacks();
        testResolvePairingSharedKey();
        testRunEntryRule();
        testUpdateMenuItem();
        testScreenItems();
        testSystemLanguages();
        testPairProtocolUri();
        testInstallerLaunchError();
        testUpdateToast();
        testUpdateToastWithTheRealService();
        testUiAccess();
        testInstallDefaultsRegistry();
        testFileLoggerFlush();
        return 0;
    });
}
