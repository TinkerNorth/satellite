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
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_set>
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

std::unordered_set<uint64_t>
collectRunningLinuxSteamAppIds(const std::vector<LinuxProcEntry>& procs) {
    std::unordered_set<uint64_t> out;
    const int selfPid = static_cast<int>(::getpid());
    for (const LinuxProcEntry& proc : procs) {
        if (!isGameProcessKillSafe(proc.pid, selfPid, proc.comm)) continue;
        if (proc.comm == "reaper") {
            for (const std::string& arg : proc.argv) {
                const size_t pos = arg.find("AppId=");
                if (pos == std::string::npos) continue;
                uint64_t id = 0;
                const std::string_view tail(arg.data() + pos + 6U, arg.size() - (pos + 6U));
                const auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), id);
                if (ec == std::errc{} && id > 0U) out.insert(id);
            }
        }
        const std::filesystem::path envPath =
            std::filesystem::path("/proc") / std::to_string(proc.pid) / "environ";
        std::ifstream ef(envPath, std::ios::binary);
        if (ef.is_open()) {
            std::ostringstream ss;
            ss << ef.rdbuf();
            if (const auto envId = parseProcEnvironSteamAppId(ss.str()); envId && *envId > 0U) {
                out.insert(*envId);
            }
        }
    }
    return out;
}

std::vector<std::pair<int, std::string>>
collectRunningLinuxExePaths(const std::vector<LinuxProcEntry>& procs) {
    std::vector<std::pair<int, std::string>> out;
    const int selfPid = static_cast<int>(::getpid());
    std::error_code ec;
    for (const LinuxProcEntry& proc : procs) {
        if (!isGameProcessKillSafe(proc.pid, selfPid, proc.comm)) continue;
        const std::filesystem::path exeLink =
            std::filesystem::path("/proc") / std::to_string(proc.pid) / "exe";
        const std::filesystem::path target = std::filesystem::read_symlink(exeLink, ec);
        if (!ec && !target.empty()) out.emplace_back(proc.pid, target.string());
    }
    return out;
}

std::string findInPath(const char* binary);

// Optional read-only Lutris SQLite (`pga.db`) loader via dlopen so Satellite keeps
// zero hard link-time dependency on libsqlite3. Falls back cleanly to YAML configs.
struct Sqlite3Db;
struct Sqlite3Stmt;

constexpr int SQLITE_OK_CODE = 0;
constexpr int SQLITE_ROW_CODE = 100;
constexpr unsigned int SQLITE_OPEN_READONLY_FLAG = 0x00000001U;
constexpr unsigned int SQLITE_OPEN_URI_FLAG = 0x00000040U;

// Queries Lutris's pga.db read-only via optional dlopen("libsqlite3.so.0")
// with ?immutable=1 so live Lutris locks never stall scans, mapping installed
// non-hidden games and local coverart/banner/hicolor icons into ctx.
void scanLutrisSqliteDb(const std::filesystem::path& dbPath, const std::filesystem::path& cacheDir,
                        const std::filesystem::path& hicolorIconsDir, LauncherScanContext& ctx,
                        std::unordered_map<std::string, LinuxCommand>& launchCmds,
                        bool hasNativeLutris, bool hasFlatpakLutris) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(dbPath, ec)) return;

    // Resolve libsqlite3 symbols lazily to keep zero link-time dependency.
    DynamicLibrary lib;
    constexpr std::array<const char*, 2> LIBS = {"libsqlite3.so.0", "libsqlite3.so"};
    if (!lib.openFirst(LIBS)) return;

    int (*openV2)(const char*, Sqlite3Db**, int, const char*) = nullptr;
    int (*closeV2)(Sqlite3Db*) = nullptr;
    int (*prepareV2)(Sqlite3Db*, const char*, int, Sqlite3Stmt**, const char**) = nullptr;
    int (*stepFn)(Sqlite3Stmt*) = nullptr;
    int (*finalizeFn)(Sqlite3Stmt*) = nullptr;
    int (*colInt)(Sqlite3Stmt*, int) = nullptr;
    int64_t (*colInt64)(Sqlite3Stmt*, int) = nullptr;
    double (*colDouble)(Sqlite3Stmt*, int) = nullptr;
    const unsigned char* (*colText)(Sqlite3Stmt*, int) = nullptr;

    if (!lib.load("sqlite3_open_v2", openV2) || !lib.load("sqlite3_close_v2", closeV2) ||
        !lib.load("sqlite3_prepare_v2", prepareV2) || !lib.load("sqlite3_step", stepFn) ||
        !lib.load("sqlite3_finalize", finalizeFn) || !lib.load("sqlite3_column_int", colInt) ||
        !lib.load("sqlite3_column_int64", colInt64) ||
        !lib.load("sqlite3_column_double", colDouble) ||
        !lib.load("sqlite3_column_text", colText)) {
        return;
    }

    // Open read-only + immutable URI to avoid creating WAL/SHM sidecar files.
    const std::string uri = "file:" + dbPath.string() + "?immutable=1";
    Sqlite3Db* db = nullptr;
    if (openV2(uri.c_str(), &db, static_cast<int>(SQLITE_OPEN_READONLY_FLAG | SQLITE_OPEN_URI_FLAG),
               nullptr) != SQLITE_OK_CODE ||
        db == nullptr) {
        if (db != nullptr) closeV2(db);
        return;
    }

    constexpr const char* SQL = "SELECT id, name, slug, directory, lastplayed, playtime, year "
                                "FROM games WHERE installed = 1 AND (hidden IS NULL OR hidden = 0)";
    Sqlite3Stmt* stmt = nullptr;
    if (prepareV2(db, SQL, -1, &stmt, nullptr) == SQLITE_OK_CODE && stmt != nullptr) {
        const std::filesystem::path coverDir = cacheDir / "coverart";
        const std::filesystem::path bannerDir = cacheDir / "banners";
        // Walk each installed row and populate metadata, local art, and launch command.
        while (stepFn(stmt) == SQLITE_ROW_CODE) {
            const int64_t rowId = colInt64(stmt, 0);
            const auto* rawName = colText(stmt, 1);
            const auto* rawSlug = colText(stmt, 2);
            const auto* rawDir = colText(stmt, 3);
            const int64_t lastPlayed = colInt64(stmt, 4);
            const double playtimeHours = colDouble(stmt, 5);
            const int year = colInt(stmt, 6);

            const std::string name =
                rawName != nullptr ? reinterpret_cast<const char*>(rawName) : "";
            const std::string slug =
                rawSlug != nullptr ? reinterpret_cast<const char*>(rawSlug) : "";
            if (name.empty() || slug.empty()) continue;

            const std::string id = "lutris:" + slug;
            if (!ctx.seenAppIds.insert(id).second) continue;

            ScannedAppEntry scanned;
            scanned.app.id = id;
            scanned.app.kind = "game";
            scanned.app.name = name;
            scanned.app.sortTitle = normalizeSortTitle(name);
            scanned.app.source = "lutris";
            scanned.app.category = "game";
            scanned.app.installed = true;
            scanned.app.closable = true;
            scanned.app.sessionModeHint = "game";
            if (lastPlayed > 0) scanned.app.lastPlayed = static_cast<uint64_t>(lastPlayed);
            if (std::isfinite(playtimeHours) && playtimeHours > 0.0) {
                const double minutes = playtimeHours * 60.0;
                const double capped =
                    std::min(minutes, static_cast<double>(std::numeric_limits<uint32_t>::max()));
                scanned.app.playtimeMinutes = static_cast<uint32_t>(capped);
            }
            if (year >= 1970 && year <= 2100) {
                scanned.app.releaseYear = static_cast<uint16_t>(year);
            }

            // Match local Lutris coverart, banners, and hicolor icons within trusted roots.
            const std::array<const char*, 3> artExts = {".jpg", ".png", ".webp"};
            for (const char* ae : artExts) {
                const std::filesystem::path cp = coverDir / (slug + ae);
                if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] &&
                    std::filesystem::is_regular_file(cp, ec)) {
                    scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                        ArtCandidate{cp, coverDir, {}, {}};
                }
                const std::filesystem::path bp = bannerDir / (slug + ae);
                if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] &&
                    std::filesystem::is_regular_file(bp, ec)) {
                    scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] =
                        ArtCandidate{bp, bannerDir, {}, {}};
                }
            }
            if (!hicolorIconsDir.empty()) {
                for (const char* sz : {"256x256", "128x128", "64x64"}) {
                    const std::filesystem::path ip =
                        hicolorIconsDir / sz / "apps" / ("lutris_" + slug + ".png");
                    if (std::filesystem::is_regular_file(ip, ec)) {
                        scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] =
                            ArtCandidate{ip, hicolorIconsDir, {}, {}};
                        break;
                    }
                }
            }

            // Record install path and prefer native Lutris launch over Flatpak when both exist.
            if (rawDir != nullptr && rawDir[0] != '\0') {
                ctx.installDirs[id] = reinterpret_cast<const char*>(rawDir);
            }
            const std::string lutrisUri = "lutris:rungameid/" + std::to_string(rowId);
            if (hasNativeLutris) {
                launchCmds[id] = LinuxCommand{"lutris", {"lutris", lutrisUri}};
            } else if (hasFlatpakLutris) {
                launchCmds[id] =
                    LinuxCommand{"flatpak", {"flatpak", "run", "net.lutris.Lutris", lutrisUri}};
            }
            ctx.entries.push_back(std::move(scanned));
        }
        finalizeFn(stmt);
    }
    closeV2(db);
}

// Parses an XDG Exec= line into program + argv, stripping desktop field codes (%u, %f, etc.).
LinuxCommand parseXdgExecCommand(std::string_view execLine) {
    LinuxCommand cmd;
    std::string cur;
    bool inSingle = false;
    bool inDouble = false;
    auto flush = [&]() {
        if (cur.empty()) return;
        if (cur.size() == 2U && cur[0] == '%') {
            cur.clear();
            return;
        }
        cmd.args.push_back(std::move(cur));
        cur.clear();
    };
    size_t i = 0;
    while (i < execLine.size()) {
        const char ch = execLine[i];
        if (ch == '\\' && !inSingle && i + 1U < execLine.size()) {
            cur.push_back(execLine[i + 1U]);
            i += 2U;
            continue;
        }
        if (ch == '\'' && !inDouble) {
            inSingle = !inSingle;
        } else if (ch == '"' && !inSingle) {
            inDouble = !inDouble;
        } else if (!inSingle && !inDouble && std::isspace(static_cast<unsigned char>(ch)) != 0) {
            flush();
        } else {
            cur.push_back(ch);
        }
        ++i;
    }
    flush();
    if (!cmd.args.empty()) cmd.program = cmd.args.front();
    return cmd;
}

bool isSafeLinuxAppIconRoot(const std::filesystem::path& dir, const std::string& home) {
    if (dir.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) return false;
    const std::filesystem::path canon = std::filesystem::weakly_canonical(dir, ec);
    if (ec || canon.empty()) return false;
    const std::string s = canon.string();
    // Never treat broad system or user home directories as a blanket app icon root.
    if (s == "/" || s == "/bin" || s == "/sbin" || s == "/usr" || s == "/usr/bin" ||
        s == "/usr/local" || s == "/usr/local/bin" || s == "/etc" || s == "/var" || s == "/tmp" ||
        s == "/home") {
        return false;
    }
    if (!home.empty()) {
        const std::filesystem::path canonHome = std::filesystem::weakly_canonical(home, ec);
        if (!ec && canon == canonHome) return false;
    }
    return true;
}

std::optional<ArtCandidate>
findLinuxThemeIcon(const std::string& iconName, const std::string& home,
                   const std::vector<std::filesystem::path>& appTrustedRoots) {
    if (iconName.empty() || isRemoteUrl(iconName)) return std::nullopt;
    std::error_code ec;
    const std::filesystem::path direct(iconName);
    if (direct.is_absolute()) {
        const std::filesystem::path canonDirect = std::filesystem::weakly_canonical(direct, ec);
        if (ec || canonDirect.empty() || !std::filesystem::is_regular_file(canonDirect, ec) || ec) {
            return std::nullopt;
        }
        std::vector<std::filesystem::path> allowedRoots = {
            "/usr/share/icons",
            "/usr/share/pixmaps",
            "/usr/local/share/icons",
            "/usr/local/share/pixmaps",
            "/var/lib/flatpak/exports/share/icons",
        };
        allowedRoots.reserve(allowedRoots.size() + appTrustedRoots.size() + 2U);
        if (!home.empty()) {
            allowedRoots.emplace_back(home + "/.local/share/icons");
            allowedRoots.emplace_back(home + "/.local/share/flatpak/exports/share/icons");
        }
        for (const auto& r : appTrustedRoots) {
            if (isSafeLinuxAppIconRoot(r, home)) allowedRoots.push_back(r);
        }
        for (const auto& root : allowedRoots) {
            if (!dirExists(root)) continue;
            const std::filesystem::path canonRoot = std::filesystem::weakly_canonical(root, ec);
            if (ec || canonRoot.empty()) continue;
            if (isCanonicalPathWithinRoot(canonDirect, canonRoot)) {
                return ArtCandidate{direct, root, {}, {}};
            }
        }
        return std::nullopt;
    }
    std::vector<std::filesystem::path> roots;
    if (!home.empty()) {
        roots.emplace_back(home + "/.local/share/icons/hicolor");
        roots.emplace_back(home + "/.local/share/flatpak/exports/share/icons/hicolor");
    }
    roots.emplace_back("/usr/share/icons/hicolor");
    roots.emplace_back("/var/lib/flatpak/exports/share/icons/hicolor");
    constexpr std::array<const char*, 4> SIZES = {"512x512", "256x256", "128x128", "64x64"};
    for (const auto& root : roots) {
        if (!dirExists(root)) continue;
        for (const char* sz : SIZES) {
            const std::filesystem::path p = root / sz / "apps" / (iconName + ".png");
            if (std::filesystem::is_regular_file(p, ec)) return ArtCandidate{p, root, {}, {}};
        }
    }
    const std::filesystem::path pixmaps("/usr/share/pixmaps");
    if (dirExists(pixmaps)) {
        for (const char* ext : {".png", ".jpg"}) {
            const std::filesystem::path p = pixmaps / (iconName + ext);
            if (std::filesystem::is_regular_file(p, ec)) return ArtCandidate{p, pixmaps, {}, {}};
        }
    }
    return std::nullopt;
}

void scanLinuxXdgDesktopGames(const std::string& home, LauncherScanContext& ctx,
                              std::unordered_map<std::string, LinuxCommand>& launchCmds) {
    std::vector<std::filesystem::path> appDirs;
    if (!home.empty()) {
        appDirs.emplace_back(home + "/.local/share/applications");
        appDirs.emplace_back(home + "/.local/share/flatpak/exports/share/applications");
    }
    appDirs.emplace_back("/usr/share/applications");
    appDirs.emplace_back("/var/lib/flatpak/exports/share/applications");

    auto isExcludedLauncher = [](std::string_view stem) {
        const std::string lower = normalizeSortTitle(stem);
        return lower == "steam" || lower == "steam-native" || lower == "com.valvesoftware.steam" ||
               lower == "heroic" || lower == "com.heroicgameslauncher.hgl" || lower == "lutris" ||
               lower == "net.lutris.lutris";
    };

    std::error_code ec;
    for (const auto& dir : appDirs) {
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.path().extension() != ".desktop") continue;
            const std::string stem = entry.path().stem().string();
            if (isExcludedLauncher(stem)) continue;
            const std::string text = readBoundedFile(entry.path(), size_t{64} * 1024U);
            if (text.empty()) continue;
            const auto parsed = parseXdgDesktopGameEntry(text, stem);
            if (!parsed || !ctx.seenAppIds.insert(parsed->id).second) continue;

            LinuxCommand cmd = parseXdgExecCommand(parsed->execCommand);
            if (cmd.program.empty()) continue;

            ScannedAppEntry scanned;
            scanned.app.id = parsed->id;
            scanned.app.kind = "game";
            scanned.app.name = parsed->name;
            scanned.app.sortTitle = normalizeSortTitle(parsed->name);
            scanned.app.source = "custom";
            scanned.app.category = "game";
            scanned.app.installed = true;
            scanned.app.closable = true;
            scanned.app.sessionModeHint = "game";

            std::vector<std::filesystem::path> appIconRoots;
            if (!parsed->workingDir.empty() && !isRemoteUrl(parsed->workingDir)) {
                appIconRoots.emplace_back(parsed->workingDir);
            }
            if (!cmd.program.empty() && !isRemoteUrl(cmd.program)) {
                const std::filesystem::path progPath(cmd.program);
                if (progPath.is_absolute() && std::filesystem::is_regular_file(progPath, ec) &&
                    progPath.has_parent_path()) {
                    appIconRoots.push_back(progPath.parent_path());
                }
            }
            if (auto icon = findLinuxThemeIcon(parsed->iconName, home, appIconRoots)) {
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] = icon;
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] = std::move(icon);
            }

            if (!parsed->workingDir.empty()) ctx.installDirs[parsed->id] = parsed->workingDir;
            launchCmds[parsed->id] = std::move(cmd);
            ctx.entries.push_back(std::move(scanned));
        }
    }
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
    LibraryIndexService::Config idxCfg;
    idxCfg.scanDebounce = DEFAULT_LIBRARY_SCAN_DEBOUNCE;
    idxCfg.maxCacheBytes = MAX_ART_CACHE_BYTES;
    idxCfg.onSnapshotUpdated = [this](uint64_t) {
        std::function<void()> cb;
        {
            const std::lock_guard<std::mutex> lock(cbMtx_);
            cb = changed_;
        }
        if (cb) cb();
    };
    libraryIndex_ = std::make_unique<LibraryIndexService>(
        [this]() { return scanLocalGamesCatalog(); }, std::move(idxCfg));
    libraryIndex_->start();
    libraryIndex_->requestRefresh(/*immediate=*/true);
    watcher_ = std::thread([this] { watchLoop(); });
}

LinuxAppsPort::~LinuxAppsPort() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (watcher_.joinable()) watcher_.join();
    if (libraryIndex_) libraryIndex_->stop();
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
    const bool prev = discoverLocalGames_.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled && libraryIndex_) libraryIndex_->requestRefresh(/*immediate=*/true);
}

LibraryScanResult LinuxAppsPort::scanLocalGamesCatalog() {
    LibraryScanResult result;
    if (!discoverLocalGames_.load(std::memory_order_acquire)) {
        const std::lock_guard<std::mutex> lock(metaMtx_);
        installDirs_.clear();
        launchCmds_.clear();
        return result;
    }

    LauncherScanContext ctx;
    std::unordered_map<std::string, LinuxCommand> launchCmds;
    const std::string home = envVal("HOME");

    // 1. Steam (native + Flatpak + Snap + SD cards + localconfig.vdf + shortcuts.vdf + 4-variant
    // art).
    for (const auto& root : linuxSteamRootCandidates()) scanSteamRootDirectory(root, ctx);

    // 2. Heroic Games Launcher (native + Flatpak + Legendary/GOG/Nile/sideload + timestamp +
    // images-cache).
    if (!home.empty()) {
        const std::array<std::filesystem::path, 2> heroicRoots = {
            std::filesystem::path(home) / ".config" / "heroic",
            std::filesystem::path(home) / ".var" / "app" / "com.heroicgameslauncher.hgl" /
                "config" / "heroic",
        };
        for (const auto& hRoot : heroicRoots) scanHeroicConfigDirectory(hRoot, ctx);
        const bool hasXdgOpen = !findInPath("xdg-open").empty();
        for (const auto& [id, uri] : ctx.launchUris) {
            if (id.starts_with("heroic:") && hasXdgOpen) {
                launchCmds[id] = LinuxCommand{"xdg-open", {"xdg-open", uri}};
            }
        }

        // 3. Lutris: read-only SQLite `pga.db` first, plus `~/.config/lutris/games/*.yml` fallback.
        const bool hasNativeLutris = !findInPath("lutris").empty();
        const bool hasFlatpakLutris =
            !findInPath("flatpak").empty() &&
            (dirExists("/var/lib/flatpak/app/net.lutris.Lutris") ||
             dirExists(home + "/.local/share/flatpak/app/net.lutris.Lutris"));
        const std::filesystem::path lutrisCache = std::filesystem::path(home) / ".cache" / "lutris";
        const std::filesystem::path hicolorIcons =
            std::filesystem::path(home) / ".local" / "share" / "icons" / "hicolor";
        scanLutrisSqliteDb(std::filesystem::path(home) / ".local" / "share" / "lutris" / "pga.db",
                           lutrisCache, hicolorIcons, ctx, launchCmds, hasNativeLutris,
                           hasFlatpakLutris);
        scanLutrisDirectories(std::filesystem::path(home) / ".config" / "lutris" / "games",
                              lutrisCache, hicolorIcons, ctx);
        for (const auto& [id, uri] : ctx.launchUris) {
            if (!id.starts_with("lutris:") || launchCmds.contains(id)) continue;
            if (hasNativeLutris) {
                launchCmds[id] = LinuxCommand{"lutris", {"lutris", uri}};
            } else if (hasFlatpakLutris) {
                launchCmds[id] =
                    LinuxCommand{"flatpak", {"flatpak", "run", "net.lutris.Lutris", uri}};
            }
        }
    }

    // 4. XDG `.desktop` games (`Categories=Game`, `NoDisplay!=true`).
    scanLinuxXdgDesktopGames(home, ctx, launchCmds);

    {
        const std::lock_guard<std::mutex> lock(metaMtx_);
        installDirs_ = std::move(ctx.installDirs);
        launchCmds_ = std::move(launchCmds);
    }

    result.entries = std::move(ctx.entries);
    return result;
}

std::vector<FoundApp> LinuxAppsPort::buildMergedCatalog(bool capToMaxApps) {
    reapSpawned();
    std::vector<FoundApp> out;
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
        bpm.sortTitle = "steam big picture";
        bpm.running = running;
        bpm.source = "steam";
        bpm.category = "launcher";
        bpm.closable = !gamescopeActive;
        bpm.sessionModeHint = "game";
        out.push_back(std::move(bpm));
    }

    if (discoverLocalGames_.load(std::memory_order_acquire) && libraryIndex_) {
        // Share one cached LibraryIndexService snapshot across list() and library() without
        // blocking ScreenWorker inside onPort(); background scan notifies changed_ when ready.
        const auto libSnap = libraryIndex_->snapshot();
        if (!libSnap || libSnap->catalogVersion == 0U) {
            libraryIndex_->requestRefresh(/*immediate=*/true);
        }
        std::vector<FoundApp> games = libSnap ? libSnap->apps : std::vector<FoundApp>{};
        if (!games.empty()) {
            const auto runningSteamIds = collectRunningLinuxSteamAppIds(snap.processes);
            const auto runningExes = collectRunningLinuxExePaths(snap.processes);
            std::unordered_map<std::string, std::string> dirs;
            {
                const std::lock_guard<std::mutex> lock(metaMtx_);
                dirs = installDirs_;
            }
            for (FoundApp& g : games) {
                bool running = (g.steamAppId && runningSteamIds.contains(*g.steamAppId));
                if (!running) {
                    if (const auto it = dirs.find(g.id); it != dirs.end() && !it->second.empty()) {
                        for (const auto& [pid, exePath] : runningExes) {
                            (void)pid;
                            if (exePath.starts_with(it->second)) {
                                running = true;
                                break;
                            }
                        }
                    }
                }
                g.running = running;
            }
            for (FoundApp& g : games) out.push_back(std::move(g));
        }
    }

    sortLibraryApps(out);
    if (capToMaxApps && out.size() + 1U > MAX_APPS) out.resize(MAX_APPS - 1U);
    return out;
}

std::vector<FoundApp> LinuxAppsPort::list() { return buildMergedCatalog(/*capToMaxApps=*/true); }

std::vector<FoundApp> LinuxAppsPort::library() {
    return buildMergedCatalog(/*capToMaxApps=*/false);
}

std::optional<AppArtFile> LinuxAppsPort::appArt(const std::string& id, std::string_view variant) {
    const ArtLookupResult res = lookupArt(id, variant, {});
    if (res.status == ArtLookupStatus::Found) return res.file;
    return std::nullopt;
}

ArtLookupResult LinuxAppsPort::lookupArt(const std::string& id, std::string_view variant,
                                         std::string_view ifNoneMatch, bool allowFallback) {
    if (!libraryIndex_) {
        return {ArtLookupStatus::NotFound, std::nullopt, {}, parseAppArtVariant(variant), {}};
    }
    return libraryIndex_->getArt(id, variant, ifNoneMatch, allowFallback);
}

uint64_t LinuxAppsPort::catalogVersion() const {
    if (!libraryIndex_) return 0;
    const auto snap = libraryIndex_->snapshot();
    return snap ? snap->catalogVersion : 0U;
}

void LinuxAppsPort::requestLibraryRefresh(bool immediate) {
    if (libraryIndex_) libraryIndex_->requestRefresh(immediate);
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
    if (id != STEAM_APP_ID) {
        std::optional<LinuxCommand> cmd;
        {
            const std::lock_guard<std::mutex> lock(metaMtx_);
            if (const auto it = launchCmds_.find(id); it != launchCmds_.end()) cmd = it->second;
        }
        if (!cmd) return EINVAL;
        const auto err = spawnCommand(*cmd);
        if (!err) {
            watchActive_.store(true, std::memory_order_release);
            wake_.notify();
        }
        return err;
    }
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
    if (id != STEAM_APP_ID) {
        std::string installDir;
        {
            const std::lock_guard<std::mutex> lock(metaMtx_);
            if (const auto it = installDirs_.find(id); it != installDirs_.end()) {
                installDir = it->second;
            }
        }
        if (installDir.empty()) return AppCloseAttempt::Refused;
        const auto procs = scanProc();
        const auto exes = collectRunningLinuxExePaths(procs);
        const int sig = force ? SIGKILL : SIGTERM;
        bool foundAny = false;
        bool signaled = false;
        for (const auto& [pid, exePath] : exes) {
            if (!exePath.starts_with(installDir)) continue;
            foundAny = true;
            const int targetPid = pid;
            const auto it =
                std::find_if(procs.begin(), procs.end(),
                             [targetPid](const LinuxProcEntry& p) { return p.pid == targetPid; });
            if (it == procs.end()) continue;
            if (sendVerifiedSignalToProcess(it->pid, it->startTimeTicks, it->comm, sig)) {
                signaled = true;
            }
        }
        if (!foundAny) return AppCloseAttempt::AlreadyStopped;
        armFastPoll();
        return signaled ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }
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
