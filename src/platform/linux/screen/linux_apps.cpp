// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_apps.h"

#include "core/screen/steam_vdf.h"
#include "platform/linux/screen/dl_loader.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <utility>

extern char** environ;

namespace satellite::screen::linuxos {

namespace {

constexpr const char* STEAM_APP_ID = "steamBigPicture";
constexpr int64_t FAST_POLL_WINDOW_MS = 10'000;
constexpr auto FAST_POLL_INTERVAL = std::chrono::milliseconds(200);
constexpr auto GRACEFUL_URI_WAIT = std::chrono::milliseconds(2500);
constexpr auto FORCE_TERM_WAIT = std::chrono::milliseconds(1000);
constexpr auto FORCE_KILL_WAIT = std::chrono::milliseconds(500);
constexpr auto CLOSE_POLL_STEP = std::chrono::milliseconds(150);

int64_t steadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string envVal(const char* name) {
    const char* const raw = std::getenv(name);
    return raw != nullptr ? std::string(raw) : std::string();
}

// ---- Minimal X11 C ABI for live _NET_CLIENT_LIST window probing -------------
struct XDisplay;
using XID = unsigned long;
using XWindow = XID;
using XAtom = unsigned long;

struct XWindowAttributesLite {
    int x;
    int y;
    int width;
    int height;
    int borderWidth;
    int depth;
    void* visual;
    XWindow root;
    int cClass;
    int bitGravity;
    int winGravity;
    int backingStore;
    unsigned long backingPlanes;
    unsigned long backingPixel;
    int saveUnder;
    XID colormap;
    int mapInstalled;
    int mapState;
    long allEventMasks;
    long yourEventMask;
    long doNotPropagateMask;
    int overrideRedirect;
    void* screen;
};

constexpr int X11_IS_VIEWABLE = 2;
constexpr unsigned long X11_ANY_PROPERTY_TYPE = 0UL;
constexpr long X11_MAX_PROP_WORDS = 4096L;

struct X11WindowProber {
    DynamicLibrary lib;
    XDisplay* (*openDisplay)(const char*) = nullptr;
    int (*closeDisplay)(XDisplay*) = nullptr;
    XWindow (*defaultRootWindow)(XDisplay*) = nullptr;
    XAtom (*internAtom)(XDisplay*, const char*, int) = nullptr;
    int (*getWindowProperty)(XDisplay*, XWindow, XAtom, long, long, int, XAtom, XAtom*, int*,
                             unsigned long*, unsigned long*, unsigned char**) = nullptr;
    int (*getWindowAttributes)(XDisplay*, XWindow, XWindowAttributesLite*) = nullptr;
    int (*freePtr)(void*) = nullptr;

    bool load() {
        constexpr std::array<const char*, 2> LIBS = {"libX11.so.6", "libX11.so"};
        if (!lib.openFirst(LIBS)) return false;
        return lib.load("XOpenDisplay", openDisplay) && lib.load("XCloseDisplay", closeDisplay) &&
               lib.load("XDefaultRootWindow", defaultRootWindow) &&
               lib.load("XInternAtom", internAtom) &&
               lib.load("XGetWindowProperty", getWindowProperty) &&
               lib.load("XGetWindowAttributes", getWindowAttributes) && lib.load("XFree", freePtr);
    }

    std::string readStringProperty(XDisplay* dpy, XWindow win, XAtom prop) const {
        if (prop == 0UL) return {};
        XAtom actualType = 0UL;
        int actualFormat = 0;
        unsigned long nitems = 0UL;
        unsigned long bytesAfter = 0UL;
        unsigned char* data = nullptr;
        const int rc =
            getWindowProperty(dpy, win, prop, 0L, X11_MAX_PROP_WORDS, 0, X11_ANY_PROPERTY_TYPE,
                              &actualType, &actualFormat, &nitems, &bytesAfter, &data);
        if (rc != 0 || data == nullptr || actualFormat != 8 || nitems == 0UL) {
            if (data != nullptr) freePtr(data);
            return {};
        }
        std::string out(reinterpret_cast<const char*>(data), static_cast<size_t>(nitems));
        freePtr(data);
        return out;
    }

    int readPidProperty(XDisplay* dpy, XWindow win, XAtom prop) const {
        if (prop == 0UL) return 0;
        XAtom actualType = 0UL;
        int actualFormat = 0;
        unsigned long nitems = 0UL;
        unsigned long bytesAfter = 0UL;
        unsigned char* data = nullptr;
        const int rc = getWindowProperty(dpy, win, prop, 0L, 1L, 0, X11_ANY_PROPERTY_TYPE,
                                         &actualType, &actualFormat, &nitems, &bytesAfter, &data);
        int pid = 0;
        if (rc == 0 && data != nullptr && actualFormat == 32 && nitems >= 1UL) {
            unsigned long rawPid = 0UL;
            std::memcpy(&rawPid, data, sizeof(rawPid));
            if (rawPid > 0UL &&
                rawPid <= static_cast<unsigned long>(std::numeric_limits<int>::max())) {
                pid = static_cast<int>(rawPid);
            }
        }
        if (data != nullptr) freePtr(data);
        return pid;
    }
};

std::string firstWmClassToken(const std::string& raw) {
    const size_t nul = raw.find('\0');
    return nul == std::string::npos ? raw : raw.substr(0, nul);
}

std::vector<LinuxWindowInfo> probeX11Windows(bool& available) {
    available = false;
    std::vector<LinuxWindowInfo> out;
    if (envVal("DISPLAY").empty()) return out;

    X11WindowProber x11;
    if (!x11.load()) return out;

    XDisplay* dpy = x11.openDisplay(nullptr);
    if (dpy == nullptr) return out;

    const XWindow root = x11.defaultRootWindow(dpy);
    const XAtom netClientList = x11.internAtom(dpy, "_NET_CLIENT_LIST", 1);
    const XAtom netWmName = x11.internAtom(dpy, "_NET_WM_NAME", 1);
    const XAtom wmName = x11.internAtom(dpy, "WM_NAME", 1);
    const XAtom wmClass = x11.internAtom(dpy, "WM_CLASS", 1);
    const XAtom netWmPid = x11.internAtom(dpy, "_NET_WM_PID", 1);

    if (netClientList != 0UL) {
        XAtom actualType = 0UL;
        int actualFormat = 0;
        unsigned long nitems = 0UL;
        unsigned long bytesAfter = 0UL;
        unsigned char* data = nullptr;
        const int rc = x11.getWindowProperty(dpy, root, netClientList, 0L, X11_MAX_PROP_WORDS, 0,
                                             X11_ANY_PROPERTY_TYPE, &actualType, &actualFormat,
                                             &nitems, &bytesAfter, &data);
        if (rc == 0 && actualFormat == 32 && data != nullptr) {
            available = true;
            for (unsigned long i = 0; i < nitems; ++i) {
                XWindow w = 0UL;
                std::memcpy(&w, data + (i * sizeof(XWindow)), sizeof(w));
                XWindowAttributesLite attrs{};
                if (x11.getWindowAttributes(dpy, w, &attrs) == 0) continue;
                LinuxWindowInfo info;
                info.mapped = attrs.mapState == X11_IS_VIEWABLE;
                info.title = x11.readStringProperty(dpy, w, netWmName);
                if (info.title.empty()) info.title = x11.readStringProperty(dpy, w, wmName);
                info.wmClass = firstWmClassToken(x11.readStringProperty(dpy, w, wmClass));
                info.pid = x11.readPidProperty(dpy, w, netWmPid);
                out.push_back(std::move(info));
            }
        }
        if (data != nullptr) x11.freePtr(data);
    }

    x11.closeDisplay(dpy);
    return out;
}

bool readProcStatLine(const std::filesystem::path& procDir, std::string& outLine) {
    std::ifstream statFile(procDir / "stat");
    return static_cast<bool>(std::getline(statFile, outLine));
}

bool isZombieOrDeadStatLine(std::string_view line) noexcept {
    const size_t closeParen = line.rfind(')');
    if (closeParen == std::string_view::npos || closeParen + 2U >= line.size()) return false;
    const char state = line[closeParen + 2U];
    return state == 'Z' || state == 'X' || state == 'x';
}

bool isExecutableFile(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), X_OK) == 0;
}

bool dirExists(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}

bool detectSteamOs() {
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (!line.starts_with("ID=") && !line.starts_with("ID_LIKE=")) continue;
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.find("steamos") != std::string::npos ||
            lower.find("bazzite") != std::string::npos ||
            lower.find("chimeraos") != std::string::npos ||
            lower.find("cachyos") != std::string::npos ||
            lower.find("nobara") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string readTextFileLimited(const std::filesystem::path& p,
                                size_t maxBytes = size_t{2} * 1024U * 1024U) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec || sz == 0U || sz > maxBytes) return {};
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return {};
    std::string out(static_cast<size_t>(sz), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

std::vector<std::filesystem::path> linuxSteamRootCandidates() {
    const std::string home = envVal("HOME");
    std::vector<std::filesystem::path> roots;
    if (home.empty()) return roots;
    const std::array<std::string, 4> cands = {
        home + "/.local/share/Steam",
        home + "/.steam/steam",
        home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam",
        home + "/snap/steam/common/.local/share/Steam",
    };
    for (const std::string& c : cands) {
        if (dirExists(c)) roots.emplace_back(c);
    }
    return roots;
}

std::string makeFileEtag(const std::filesystem::path& p) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec) return {};
    const auto mt = std::filesystem::last_write_time(p, ec);
    const auto ticks = ec ? 0LL : static_cast<long long>(mt.time_since_epoch().count());
    return "\"" + std::to_string(sz) + "-" + std::to_string(ticks) + "\"";
}

std::optional<std::filesystem::path> findSteamArtPath(uint64_t appId, std::string_view variant) {
    const auto rels = steamArtCandidateRelativePaths(appId, variant);
    for (const auto& root : linuxSteamRootCandidates()) {
        const std::filesystem::path cacheDir = root / "appcache" / "librarycache";
        if (!dirExists(cacheDir)) continue;
        for (const std::string& rel : rels) {
            std::filesystem::path candidate = cacheDir / rel;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
        }
    }
    return std::nullopt;
}

std::vector<int> findLinuxPidsForSteamApp(uint64_t appId,
                                          const std::vector<LinuxProcEntry>& procs) {
    const int selfPid = static_cast<int>(::getpid());
    std::vector<int> matched;
    for (const LinuxProcEntry& proc : procs) {
        if (!isGameProcessKillSafe(proc.pid, selfPid, proc.comm)) continue;
        // Multi-signal check 1: /proc/<pid>/environ SteamAppId / SteamGameId
        const std::filesystem::path envPath =
            std::filesystem::path("/proc") / std::to_string(proc.pid) / "environ";
        std::ifstream ef(envPath, std::ios::binary);
        if (ef.is_open()) {
            std::ostringstream ss;
            ss << ef.rdbuf();
            if (const auto envId = parseProcEnvironSteamAppId(ss.str()); envId && *envId == appId) {
                matched.push_back(proc.pid);
                continue;
            }
        }
        // Multi-signal check 2: Steam `reaper` carrying `AppId=<id>` in argv
        if (proc.comm == "reaper") {
            const std::string needle = "AppId=" + std::to_string(appId);
            for (const std::string& arg : proc.argv) {
                if (arg.find(needle) != std::string::npos) {
                    matched.push_back(proc.pid);
                    break;
                }
            }
        }
    }
    return matched;
}

struct LinuxDiscoveredGame {
    FoundApp app;
    std::string installDir;
};

std::vector<LinuxDiscoveredGame> discoverLinuxLocalGames(const std::vector<LinuxProcEntry>& procs) {
    std::vector<LinuxDiscoveredGame> out;
    std::vector<uint64_t> seenSteamIds;

    // 1. Steam libraryfolders.vdf + appmanifest_*.acf across all mounted drives/SD cards
    for (const auto& root : linuxSteamRootCandidates()) {
        std::vector<std::string> libs = {root.string()};
        const std::string vdf = readTextFileLimited(root / "steamapps" / "libraryfolders.vdf");
        if (!vdf.empty()) {
            for (std::string& p : parseSteamLibraryFolders(vdf)) {
                if (std::find(libs.begin(), libs.end(), p) == libs.end()) {
                    libs.push_back(std::move(p));
                }
            }
        }
        for (const std::string& lib : libs) {
            const std::filesystem::path steamapps = std::filesystem::path(lib) / "steamapps";
            std::error_code ec;
            if (!std::filesystem::is_directory(steamapps, ec)) continue;
            for (const auto& entry : std::filesystem::directory_iterator(steamapps, ec)) {
                const std::string fname = entry.path().filename().string();
                if (!fname.starts_with("appmanifest_") || !fname.ends_with(".acf")) continue;
                const std::string acf = readTextFileLimited(entry.path(), size_t{256} * 1024U);
                const auto parsed = parseSteamAppManifest(acf);
                if (!parsed || !parsed->fullyInstalled()) continue;
                if (isSteamToolOrRuntime(parsed->appId, parsed->name, parsed->installDir)) continue;
                if (std::find(seenSteamIds.begin(), seenSteamIds.end(), parsed->appId) !=
                    seenSteamIds.end()) {
                    continue;
                }
                seenSteamIds.push_back(parsed->appId);

                FoundApp fa;
                fa.id = "steam:" + std::to_string(parsed->appId);
                fa.kind = "game";
                fa.name = parsed->name;
                fa.source = "steam";
                fa.category = "game";
                fa.steamAppId = parsed->appId;
                fa.closable = true;
                fa.sessionModeHint = "game";
                if (const auto art = findSteamArtPath(parsed->appId, "capsule")) {
                    fa.hasArt = true;
                    fa.artEtag = makeFileEtag(*art);
                }
                fa.running = !findLinuxPidsForSteamApp(parsed->appId, procs).empty();
                out.push_back({std::move(fa), parsed->installDir});
            }
        }
    }

    // 2. Heroic Games Launcher installed.json (Legendary / GOG)
    const std::string home = envVal("HOME");
    if (!home.empty()) {
        const std::array<std::string, 3> heroicPaths = {
            home + "/.config/heroic/legendaryConfig/legendary/installed.json",
            home + "/.config/heroic/gog_store/installed.json",
            home + "/.var/app/com.heroicgameslauncher.hgl/config/heroic/legendaryConfig/legendary/"
                   "installed.json",
        };
        for (const std::string& hp : heroicPaths) {
            const std::string text = readTextFileLimited(hp);
            if (text.empty()) continue;
            for (const DiscoveredLauncherGame& g : parseHeroicInstalledJson(text)) {
                FoundApp fa;
                fa.id = g.id;
                fa.kind = "game";
                fa.name = g.name;
                fa.source = g.source;
                fa.category = "game";
                fa.closable = true;
                fa.sessionModeHint = "game";
                out.push_back({std::move(fa), g.installDir});
            }
        }
    }
    return out;
}

std::string findInPath(const char* binary) {
    const std::string pathEnv = envVal("PATH");
    size_t pos = 0;
    while (pos <= pathEnv.size()) {
        const size_t colon = pathEnv.find(':', pos);
        const std::string dir =
            colon == std::string::npos ? pathEnv.substr(pos) : pathEnv.substr(pos, colon - pos);
        if (!dir.empty()) {
            const std::string candidate = dir + "/" + binary;
            if (isExecutableFile(candidate)) return candidate;
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return {};
}

std::vector<std::pair<std::string, std::string>> readCurrentEnv() {
    std::vector<std::pair<std::string, std::string>> out;
    if (environ == nullptr) return out;
    for (char** p = environ; *p != nullptr; ++p) {
        const std::string_view entry(*p);
        const size_t eq = entry.find('=');
        if (eq == std::string_view::npos) continue;
        out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
    }
    return out;
}

bool readLiveProcComm(int pid, std::string& outComm) {
    std::ifstream commFile(std::filesystem::path("/proc") / std::to_string(pid) / "comm");
    return static_cast<bool>(std::getline(commFile, outComm));
}

} // namespace

bool sendVerifiedSignalToProcess(int pid, uint64_t expectedStartTimeTicks,
                                 std::string_view expectedComm, int sig) {
    const int selfPid = static_cast<int>(::getpid());
    if (!isProcessKillSafe(pid, selfPid, expectedComm)) return false;

    const std::filesystem::path procDir = std::filesystem::path("/proc") / std::to_string(pid);
    std::string statLine;
    if (!readProcStatLine(procDir, statLine) || isZombieOrDeadStatLine(statLine)) return false;

    std::string liveComm;
    if (!readLiveProcComm(pid, liveComm)) return false;
    if (!isProcessKillSafe(pid, selfPid, liveComm)) return false;
    if (!expectedComm.empty() && liveComm != expectedComm) return false;

    const std::optional<uint64_t> liveStart = parseProcStatStartTime(statLine);
    if (expectedStartTimeTicks != 0U && (!liveStart || *liveStart != expectedStartTimeTicks)) {
        return false;
    }

    return ::kill(static_cast<pid_t>(pid), sig) == 0;
}

LinuxAppsPort::LinuxAppsPort() {
    watcher_ = std::thread([this] { watchLoop(); });
}

LinuxAppsPort::~LinuxAppsPort() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (watcher_.joinable()) watcher_.join();
    reapSpawned();
}

void LinuxAppsPort::setChangeCallback(std::function<void()> changed) {
    const std::lock_guard<std::mutex> lock(cbMtx_);
    changed_ = std::move(changed);
}

LinuxSteamPlan LinuxAppsPort::discoverSteam() const {
    LinuxSteamProbe probe;
    probe.isSteamOs = detectSteamOs();
    probe.hasGamescopeDisplay = !envVal("GAMESCOPE_WAYLAND_DISPLAY").empty();

    const std::string home = envVal("HOME");
    const std::array<std::string, 4> nativeCandidates = {
        "/usr/bin/steam",
        "/usr/games/steam",
        "/usr/local/bin/steam",
        home.empty() ? std::string() : home + "/.local/share/Steam/steam.sh",
    };
    for (const std::string& cand : nativeCandidates) {
        if (isExecutableFile(cand)) {
            probe.nativeSteamBinary = cand;
            break;
        }
    }

    probe.hasFlatpakBinary = !findInPath("flatpak").empty();
    const bool sysFlatpak = dirExists("/var/lib/flatpak/app/com.valvesoftware.Steam");
    const bool usrFlatpak =
        !home.empty() && dirExists(home + "/.local/share/flatpak/app/com.valvesoftware.Steam");
    probe.hasFlatpakSteam = sysFlatpak || usrFlatpak;

    if (isExecutableFile("/snap/bin/steam")) probe.snapSteamBinary = "/snap/bin/steam";
    return planLinuxSteam(probe);
}

std::vector<LinuxProcEntry> LinuxAppsPort::scanProc() const {
    std::vector<LinuxProcEntry> out;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.empty() || !std::all_of(name.begin(), name.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            continue;
        }
        int pid = 0;
        const auto [ptr, numEc] = std::from_chars(name.data(), name.data() + name.size(), pid);
        if (numEc != std::errc{} || ptr != name.data() + name.size() || pid <= 0) continue;
        std::string statLine;
        if (!readProcStatLine(entry.path(), statLine) || isZombieOrDeadStatLine(statLine)) continue;

        std::ifstream commFile(entry.path() / "comm");
        std::string comm;
        if (!std::getline(commFile, comm)) continue;

        std::ifstream cmdFile(entry.path() / "cmdline", std::ios::binary);
        std::ostringstream ss;
        ss << cmdFile.rdbuf();
        LinuxProcEntry proc;
        proc.pid = pid;
        proc.comm = std::move(comm);
        proc.argv = parseProcCmdline(ss.str());
        proc.startTimeTicks = parseProcStatStartTime(statLine).value_or(0U);
        proc.ppid = parseProcStatPpid(statLine).value_or(0);
        out.push_back(std::move(proc));
    }
    return out;
}

LinuxSteamRuntimeSnapshot LinuxAppsPort::scanRuntime() const {
    LinuxSteamRuntimeSnapshot snap;
    snap.processes = scanProc();
    snap.windows = probeX11Windows(snap.windowProbeAvailable);
    snap.bigPictureClosedSignal = bigPictureClosedSignal_.load(std::memory_order_acquire);
    return snap;
}

void LinuxAppsPort::armFastPoll() {
    fastPollUntilMs_.store(steadyNowMs() + FAST_POLL_WINDOW_MS, std::memory_order_release);
    watchActive_.store(true, std::memory_order_release);
    wake_.notify();
}

void LinuxAppsPort::notifyIfRunningChanged(bool running) {
    const bool prev = lastRunning_.exchange(running, std::memory_order_relaxed);
    if (running == prev) return;
    std::function<void()> cb;
    {
        const std::lock_guard<std::mutex> lock(cbMtx_);
        cb = changed_;
    }
    if (cb) cb();
}

bool LinuxAppsPort::waitForExit(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!evaluateLinuxSteamRunning(scanRuntime())) return true;
        std::this_thread::sleep_for(CLOSE_POLL_STEP);
    }
    return !evaluateLinuxSteamRunning(scanRuntime());
}

std::optional<int64_t> LinuxAppsPort::spawnCommand(const LinuxCommand& cmd) const {
    if (cmd.program.empty() || cmd.args.empty()) return ENOENT;
    std::string execPath = cmd.program;
    if (execPath.find('/') == std::string::npos) {
        execPath = findInPath(cmd.program.c_str());
        if (execPath.empty()) return ENOENT;
    }

    const auto cleanedEnv = scrubAppImageEnvironment(readCurrentEnv());
    std::vector<std::string> envStrings;
    envStrings.reserve(cleanedEnv.size());
    for (const auto& [k, v] : cleanedEnv) {
        std::string entry;
        entry.reserve(k.size() + 1U + v.size());
        entry.append(k);
        entry.push_back('=');
        entry.append(v);
        envStrings.push_back(std::move(entry));
    }
    std::vector<char*> envp;
    envp.reserve(envStrings.size() + 1);
    for (std::string& s : envStrings) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::vector<std::string> argCopy = cmd.args;
    std::vector<char*> argv;
    argv.reserve(argCopy.size() + 1);
    for (std::string& a : argCopy) argv.push_back(a.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = 0;
    const int rc =
        ::posix_spawn(&pid, execPath.c_str(), &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return static_cast<int64_t>(rc);
    if (pid > 0) {
        const std::lock_guard<std::mutex> lock(spawnedMtx_);
        spawnedPids_.push_back(pid);
    }
    reapSpawned();
    return std::nullopt;
}

bool LinuxAppsPort::reapSpawned() const {
    const std::lock_guard<std::mutex> lock(spawnedMtx_);
    auto it = spawnedPids_.begin();
    while (it != spawnedPids_.end()) {
        int status = 0;
        const pid_t r = ::waitpid(*it, &status, WNOHANG);
        if (r > 0 || (r < 0 && errno == ECHILD)) {
            it = spawnedPids_.erase(it);
        } else {
            ++it;
        }
    }
    return !spawnedPids_.empty();
}

void LinuxAppsPort::setDiscoverLocalGames(bool enabled) {
    discoverLocalGames_.store(enabled, std::memory_order_release);
}

std::vector<FoundApp> LinuxAppsPort::list() {
    reapSpawned();
    std::vector<FoundApp> apps;
    const LinuxSteamPlan plan = discoverSteam();
    const LinuxSteamRuntimeSnapshot snap = scanRuntime();
    const bool gamescopeActive = isGamescopeSessionActive(snap.processes);

    if (plan.kind != LinuxSteamInstallKind::None) {
        const bool running = evaluateLinuxSteamRunning(snap);
        lastRunning_.store(running, std::memory_order_relaxed);
        if (running) {
            watchActive_.store(true, std::memory_order_release);
            wake_.notify();
        }
        FoundApp bpm;
        bpm.id = STEAM_APP_ID;
        bpm.kind = STEAM_APP_ID;
        bpm.name = "Steam Big Picture";
        bpm.running = running;
        bpm.source = "steam";
        bpm.category = "launcher";
        bpm.closable = !gamescopeActive;
        bpm.sessionModeHint = "game";
        apps.push_back(std::move(bpm));
    }

    if (discoverLocalGames_.load(std::memory_order_acquire)) {
        const auto games = discoverLinuxLocalGames(snap.processes);
        // Surface running games first, then fill up to MAX_APPS - 2 slots for lean v6 cards.
        for (const auto& g : games) {
            if (apps.size() + 1U >= MAX_APPS) break;
            if (g.app.running) apps.push_back(g.app);
        }
        for (const auto& g : games) {
            if (apps.size() + 1U >= MAX_APPS) break;
            if (!g.app.running) apps.push_back(g.app);
        }
    }
    return apps;
}

std::vector<FoundApp> LinuxAppsPort::library() {
    reapSpawned();
    std::vector<FoundApp> out;
    const LinuxSteamPlan plan = discoverSteam();
    const LinuxSteamRuntimeSnapshot snap = scanRuntime();
    const bool gamescopeActive = isGamescopeSessionActive(snap.processes);
    if (plan.kind != LinuxSteamInstallKind::None) {
        FoundApp bpm;
        bpm.id = STEAM_APP_ID;
        bpm.kind = STEAM_APP_ID;
        bpm.name = "Steam Big Picture";
        bpm.running = evaluateLinuxSteamRunning(snap);
        bpm.source = "steam";
        bpm.category = "launcher";
        bpm.closable = !gamescopeActive;
        bpm.sessionModeHint = "game";
        out.push_back(std::move(bpm));
    }
    if (discoverLocalGames_.load(std::memory_order_acquire)) {
        for (auto& g : discoverLinuxLocalGames(snap.processes)) out.push_back(std::move(g.app));
    }
    return out;
}

std::optional<AppArtFile> LinuxAppsPort::appArt(const std::string& id, std::string_view variant) {
    const auto appId = parseSteamAppIdString(id);
    if (!appId) return std::nullopt;
    const auto artPath = findSteamArtPath(*appId, variant);
    if (!artPath) return std::nullopt;
    std::string bytes = readTextFileLimited(*artPath, size_t{8} * 1024U * 1024U);
    if (bytes.empty()) return std::nullopt;
    AppArtFile file;
    file.contentType = (artPath->extension() == ".png") ? "image/png" : "image/jpeg";
    file.etag = makeFileEtag(*artPath);
    file.bytes = std::move(bytes);
    return file;
}

std::optional<int64_t> LinuxAppsPort::start(const std::string& id) {
    if (const auto steamId = parseSteamAppIdString(id)) {
        const LinuxSteamPlan plan = discoverSteam();
        if (plan.kind == LinuxSteamInstallKind::None) return ENOENT;
        LinuxCommand cmd = plan.bringForwardBigPicture;
        if (!cmd.args.empty()) cmd.args.back() = "steam://rungameid/" + std::to_string(*steamId);
        const auto err = spawnCommand(cmd);
        if (!err) {
            watchActive_.store(true, std::memory_order_release);
            wake_.notify();
        }
        return err;
    }
    if (id != STEAM_APP_ID) return EINVAL;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind == LinuxSteamInstallKind::None) return ENOENT;
    bigPictureClosedSignal_.store(false, std::memory_order_release);
    // Avoid spawning another `-gamepadui` parent process when Steam is already running.
    const bool steamAlreadyRunning = findSteamProcessPid(scanProc()).has_value();
    const LinuxCommand& cmd =
        steamAlreadyRunning ? plan.bringForwardBigPicture : plan.launchBigPicture;
    const std::optional<int64_t> err = spawnCommand(cmd);
    if (!err) {
        watchActive_.store(true, std::memory_order_release);
        wake_.notify();
    }
    return err;
}

void LinuxAppsPort::bringForward(const std::string& id) {
    if (parseSteamAppIdString(id).has_value()) return;
    if (id != STEAM_APP_ID) return;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind == LinuxSteamInstallKind::None) return;
    bigPictureClosedSignal_.store(false, std::memory_order_release);
    const std::optional<int64_t> err = spawnCommand(plan.bringForwardBigPicture);
    if (!err) wake_.notify();
}

AppCloseAttempt LinuxAppsPort::askToClose(const std::string& id, bool force) {
    if (isAppIdDenylisted(id)) return AppCloseAttempt::Refused;
    if (const auto steamId = parseSteamAppIdString(id)) {
        const auto procs = scanProc();
        const std::vector<int> pids = findLinuxPidsForSteamApp(*steamId, procs);
        if (pids.empty()) return AppCloseAttempt::AlreadyStopped;
        bool signaled = false;
        const int sig = force ? SIGKILL : SIGTERM;
        for (const int pid : pids) {
            const auto it = std::find_if(procs.begin(), procs.end(),
                                         [pid](const LinuxProcEntry& p) { return p.pid == pid; });
            if (it == procs.end()) continue;
            if (!isGameProcessKillSafe(it->pid, static_cast<int>(::getpid()), it->comm)) continue;
            if (sendVerifiedSignalToProcess(it->pid, it->startTimeTicks, it->comm, sig)) {
                signaled = true;
            }
        }
        armFastPoll();
        return signaled ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }
    if (id != STEAM_APP_ID) return AppCloseAttempt::Refused;
    const LinuxSteamPlan plan = discoverSteam();
    const LinuxSteamRuntimeSnapshot snap = scanRuntime();
    if (isGamescopeSessionActive(snap.processes)) return AppCloseAttempt::Refused;
    if (!evaluateLinuxSteamRunning(snap)) {
        notifyIfRunningChanged(false);
        return AppCloseAttempt::AlreadyStopped;
    }

    const int selfPid = static_cast<int>(::getpid());
    const bool gamescopeActive = isGamescopeSessionActive(snap.processes);

    if (!force) {
        bool uriSpawned = false;
        if (plan.kind != LinuxSteamInstallKind::None) {
            uriSpawned = !spawnCommand(plan.closeBigPicture).has_value();
        }
        if (uriSpawned) {
            if (!snap.windowProbeAvailable && !gamescopeActive) {
                bigPictureClosedSignal_.store(true, std::memory_order_release);
            }
            if (waitForExit(GRACEFUL_URI_WAIT)) {
                notifyIfRunningChanged(false);
                armFastPoll();
                return AppCloseAttempt::AlreadyStopped;
            }
        }
        // Fallback when steam://close/bigpicture was ignored or unavailable: send
        // verified SIGTERM to matching non-denylisted targets (never gamescope-session).
        bool sentAny = false;
        for (const LinuxProcessTarget& target :
             findSteamCloseTargets(scanProc(), selfPid, gamescopeActive)) {
            if (sendVerifiedSignalToProcess(target.pid, target.startTimeTicks, target.comm,
                                            SIGTERM)) {
                sentAny = true;
            }
        }
        armFastPoll();
        if (!evaluateLinuxSteamRunning(scanRuntime())) {
            notifyIfRunningChanged(false);
            return AppCloseAttempt::AlreadyStopped;
        }
        return (uriSpawned || sentAny) ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }

    // Force close (`force == true`): Flatpak kill when applicable, then verified
    // SIGTERM -> SIGKILL strictly guarded by PID + start-time + OS-shell denylist.
    bool acted = false;
    if (plan.kind == LinuxSteamInstallKind::Flatpak && !gamescopeActive &&
        !plan.forceKillCommand.program.empty()) {
        if (!spawnCommand(plan.forceKillCommand).has_value()) {
            acted = true;
            if (waitForExit(FORCE_TERM_WAIT)) {
                bigPictureClosedSignal_.store(true, std::memory_order_release);
                notifyIfRunningChanged(false);
                armFastPoll();
                return AppCloseAttempt::AlreadyStopped;
            }
        }
    }

    const std::vector<LinuxProcessTarget> targets =
        findSteamCloseTargets(scanProc(), selfPid, gamescopeActive);
    for (const LinuxProcessTarget& target : targets) {
        if (sendVerifiedSignalToProcess(target.pid, target.startTimeTicks, target.comm, SIGTERM)) {
            acted = true;
        }
    }
    if (acted && waitForExit(FORCE_TERM_WAIT)) {
        bigPictureClosedSignal_.store(true, std::memory_order_release);
        notifyIfRunningChanged(false);
        armFastPoll();
        return AppCloseAttempt::AlreadyStopped;
    }
    for (const LinuxProcessTarget& target : targets) {
        if (sendVerifiedSignalToProcess(target.pid, target.startTimeTicks, target.comm, SIGKILL)) {
            acted = true;
        }
    }
    if (acted && waitForExit(FORCE_KILL_WAIT)) {
        bigPictureClosedSignal_.store(true, std::memory_order_release);
        notifyIfRunningChanged(false);
        armFastPoll();
        return AppCloseAttempt::AlreadyStopped;
    }
    armFastPoll();
    return acted ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
}

void LinuxAppsPort::cancelStart(const std::string& id, bool force) {
    if (isAppIdDenylisted(id) || id != STEAM_APP_ID) return;
    if (askToClose(id, force) == AppCloseAttempt::Refused) armFastPoll();
}

void LinuxAppsPort::watchLoop() {
    using Clock = std::chrono::steady_clock;
    constexpr auto POLL_INTERVAL = std::chrono::seconds(1);
    constexpr int IDLE_POLLS_AFTER_STOP = 12;
    int quietPolls = 0;

    while (!stopping_.load(std::memory_order_acquire)) {
        const bool hasPendingChildren = reapSpawned();
        const bool inFastPoll = steadyNowMs() < fastPollUntilMs_.load(std::memory_order_acquire);
        if (!watchActive_.load(std::memory_order_acquire) && !inFastPoll) {
            if (hasPendingChildren) {
                wake_.wait(Clock::now() + POLL_INTERVAL);
                continue;
            }
            wake_.wait(std::nullopt);
            quietPolls = 0;
            continue;
        }
        const bool running = evaluateLinuxSteamRunning(scanRuntime());
        notifyIfRunningChanged(running);
        if (running) {
            quietPolls = 0;
        } else if (!inFastPoll && ++quietPolls >= IDLE_POLLS_AFTER_STOP) {
            watchActive_.store(false, std::memory_order_release);
            continue;
        }
        wake_.wait(Clock::now() + (inFastPoll ? FAST_POLL_INTERVAL : POLL_INTERVAL));
    }
}

} // namespace satellite::screen::linuxos
