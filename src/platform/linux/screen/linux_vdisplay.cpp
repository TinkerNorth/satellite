// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_vdisplay.h"

#include "core/byte_order.h"
#include "core/hex.h"
#include "core/json.h"
#include "platform/linux/screen/portal_pipewire_capture.h"
#include "platform/linux/screen/wayland_image_copy_capture.h"

#include <cstdio>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string_view>

extern char** environ;

namespace satellite::screen::linuxos {

namespace {

constexpr std::array<uint8_t, 6> SWAY_IPC_MAGIC = {'i', '3', '-', 'i', 'p', 'c'};
constexpr size_t SWAY_IPC_HEADER_SIZE = 14U;
constexpr size_t MAX_IPC_REPLY_BYTES = size_t{1024} * size_t{1024};

bool probeKwinVersion(uint32_t& outMajor, uint32_t& outMinor) {
    int pipeFds[2] = {-1, -1};
    if (::pipe(pipeFds) != 0) return false;

    posix_spawn_file_actions_t actions{};
    if (posix_spawn_file_actions_init(&actions) != 0) {
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        return false;
    }
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
    posix_spawn_file_actions_addclose(&actions, pipeFds[1]);

    char prog[] = "kwin_wayland";
    char arg1[] = "--version";
    char* const argv[] = {prog, arg1, nullptr};
    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, prog, &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipeFds[1]);
    if (rc != 0) {
        ::close(pipeFds[0]);
        return false;
    }

    char line[128] = {};
    size_t got = 0U;
    while (got + 1U < sizeof(line)) {
        const ssize_t n = ::read(pipeFds[0], line + got, sizeof(line) - 1U - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    ::close(pipeFds[0]);

    int status = 0;
    pid_t waited = -1;
    do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return false;

    const char* p = line;
    const char* end = line + got;
    if (const auto* nl = static_cast<const char*>(std::memchr(p, '\n', got)); nl != nullptr) {
        end = nl;
    }
    const auto stripPrefix = [&](const char* prefix, size_t prefixLen) -> bool {
        if (static_cast<size_t>(end - p) >= prefixLen && std::memcmp(p, prefix, prefixLen) == 0) {
            p += prefixLen;
            return true;
        }
        return false;
    };
    if (!stripPrefix("kwin ", 5U) && !stripPrefix("kwin_wayland ", 13U)) return false;

    uint32_t maj = 0U;
    uint32_t min = 0U;
    const auto r1 = std::from_chars(p, end, maj);
    if (r1.ec != std::errc{} || r1.ptr == end || *r1.ptr != '.') return false;
    const auto r2 = std::from_chars(r1.ptr + 1, end, min);
    if (r2.ec != std::errc{}) return false;
    outMajor = maj;
    outMinor = min;
    return true;
}

constexpr const char* KWIN_BUS = "org.kde.KWin";
constexpr const char* KWIN_SCREENCAST_PATH = "/org/kde/KWin/ScreenCast";
constexpr const char* KWIN_SCREENCAST_IFACE = "org.kde.KWin.ScreenCast";
constexpr const char* KWIN_STREAM_IFACE = "org.kde.KWin.ScreenCastStream";

constexpr const char* MUTTER_BUS = "org.gnome.Mutter.ScreenCast";
constexpr const char* MUTTER_PATH = "/org/gnome/Mutter/ScreenCast";
constexpr const char* MUTTER_IFACE = "org.gnome.Mutter.ScreenCast";
constexpr const char* MUTTER_SESSION_IFACE = "org.gnome.Mutter.ScreenCast.Session";
constexpr const char* MUTTER_STREAM_IFACE = "org.gnome.Mutter.ScreenCast.Stream";

constexpr const char* PORTAL_BUS = "org.freedesktop.portal.Desktop";
constexpr const char* PORTAL_PATH = "/org/freedesktop/portal/desktop";
constexpr const char* PORTAL_SCREENCAST_IFACE = "org.freedesktop.portal.ScreenCast";
constexpr uint32_t PORTAL_SOURCE_VIRTUAL_BIT = 4U;

std::string envVar(const char* name) {
    const char* const raw = std::getenv(name);
    return raw != nullptr ? std::string(raw) : std::string();
}

uint32_t fnv1a32(std::string_view text) noexcept {
    uint32_t hash = 2166136261U;
    constexpr std::array<uint8_t, 4> TAG = {'l', 'n', 'x', ':'};
    for (const uint8_t b : TAG) {
        hash ^= b;
        hash *= 16777619U;
    }
    for (const char ch : text) {
        hash ^= static_cast<uint8_t>(ch);
        hash *= 16777619U;
    }
    return hash;
}

int connectUnixSocket(const std::string& path, int timeoutMs) noexcept {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1U);

    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) return fd;
    if (errno != EINPROGRESS) {
        static_cast<void>(::close(fd));
        return -1;
    }

    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    if (::poll(&pfd, 1, timeoutMs) <= 0) {
        static_cast<void>(::close(fd));
        return -1;
    }
    int soErr = 0;
    socklen_t errLen = sizeof(soErr);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &errLen) != 0 || soErr != 0) {
        static_cast<void>(::close(fd));
        return -1;
    }
    return fd;
}

bool writeAllFd(int fd, std::span<const uint8_t> data, int timeoutMs) noexcept {
    size_t sent = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(left, 1))) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool readExactFd(int fd, std::span<uint8_t> dst, int timeoutMs) noexcept {
    size_t got = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (got < dst.size()) {
        const ssize_t n = ::recv(fd, dst.data() + got, dst.size() - got, 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(left, 1))) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

std::string resolveHyprlandSocketPath() {
    const std::string sig = envVar("HYPRLAND_INSTANCE_SIGNATURE");
    if (sig.empty()) return {};
    const std::string runtimeDir = envVar("XDG_RUNTIME_DIR");
    if (!runtimeDir.empty()) {
        const std::string modern = runtimeDir + "/hypr/" + sig + "/.socket.sock";
        std::error_code ec;
        if (std::filesystem::exists(modern, ec)) return modern;
    }
    return "/tmp/hypr/" + sig + "/.socket.sock";
}

std::string readReplyObjectPath(const DbusApi& api, DBusMessage* reply) {
    if (reply == nullptr) return {};
    DBusIterBuf iter{};
    if (api.msgIterInit(reply, &iter) == 0U) return {};
    if (api.msgIterGetArgType(&iter) != DBUS_TYPE_OBJECT_PATH_CODE) return {};
    const char* const raw = dbusReadString(api, iter);
    return raw != nullptr ? std::string(raw) : std::string();
}

uint32_t waitForNodeIdSignal(const DbusPrivateConnection& bus, const char* iface,
                             const char* signalName, const std::string& expectedPath,
                             int timeoutMs) {
    const DbusApi& api = bus.api();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        while (DBusMessage* const raw = api.connPopMessage(bus.raw())) {
            const DbusMessageHandle msg(&api, raw);
            if (api.msgIsSignal(msg.get(), iface, signalName) == 0U) continue;
            const char* const path = api.msgGetPath(msg.get());
            if (path == nullptr || expectedPath != path) continue;
            DBusIterBuf iter{};
            if (api.msgIterInit(msg.get(), &iter) != 0U &&
                api.msgIterGetArgType(&iter) == DBUS_TYPE_UINT32_CODE) {
                uint32_t nodeId = 0U;
                api.msgIterGetBasic(&iter, &nodeId);
                if (nodeId > 0U) return nodeId;
            }
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (left <= 0) break;
        const int slice = static_cast<int>(std::min<int64_t>(left, 100));
        if (api.connReadWrite(bus.raw(), slice) == 0U) break;
    }
    return 0U;
}

std::set<std::string> extractSwayHeadlessNames(std::string_view jsonText) {
    std::set<std::string> names;
    const nlohmann::json parsed =
        nlohmann::json::parse(jsonText, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) return names;
    for (const nlohmann::json& entry : parsed) {
        if (!entry.is_object()) continue;
        const auto it = entry.find("name");
        if (it == entry.end() || !it->is_string()) continue;
        const std::string name = it->get<std::string>();
        if (name.starts_with("HEADLESS-")) names.insert(name);
    }
    return names;
}

} // namespace

std::string formatLinuxDisplayId(std::string_view outputName) {
    return "disp:" + hexEncodeBE32(fnv1a32(outputName));
}

std::vector<std::string> buildHyprlandCreateCommands(std::string_view outputName, uint32_t width,
                                                     uint32_t height, uint32_t refreshHz,
                                                     bool hdr10) {
    const uint32_t w = std::max(width, VDISPLAY_MIN_WIDTH);
    const uint32_t h = std::max(height, VDISPLAY_MIN_HEIGHT);
    const uint32_t hz = std::clamp(refreshHz, 30U, VDISPLAY_LINUX_HIGH_HZ);
    std::string modeCmd = "keyword monitor " + std::string(outputName) + "," + std::to_string(w) +
                          "x" + std::to_string(h) + "@" + std::to_string(hz) + ",auto,1";
    if (hdr10) modeCmd += ",bitdepth,10,cm,hdr";
    return {
        "output create headless " + std::string(outputName),
        std::move(modeCmd),
    };
}

std::string buildHyprlandRemoveCommand(std::string_view outputName) {
    return "output remove " + std::string(outputName);
}

std::vector<uint8_t> encodeSwayIpcMessage(uint32_t msgType, std::string_view payload) {
    std::vector<uint8_t> out(SWAY_IPC_HEADER_SIZE + payload.size(), 0U);
    std::memcpy(out.data(), SWAY_IPC_MAGIC.data(), SWAY_IPC_MAGIC.size());
    satellite::writeLE32(out.data() + 6U, static_cast<uint32_t>(payload.size()));
    satellite::writeLE32(out.data() + 10U, msgType);
    if (!payload.empty()) {
        std::memcpy(out.data() + SWAY_IPC_HEADER_SIZE, payload.data(), payload.size());
    }
    return out;
}

bool decodeSwayIpcHeader(std::span<const uint8_t> header, uint32_t& outLen,
                         uint32_t& outType) noexcept {
    if (header.size() < SWAY_IPC_HEADER_SIZE) return false;
    if (std::memcmp(header.data(), SWAY_IPC_MAGIC.data(), SWAY_IPC_MAGIC.size()) != 0) {
        return false;
    }
    outLen = satellite::readLE32(header.data() + 6U);
    outType = satellite::readLE32(header.data() + 10U);
    return true;
}

std::optional<std::string> parseSwayCreatedHeadlessOutput(std::string_view outputsBeforeJson,
                                                          std::string_view outputsAfterJson) {
    const std::set<std::string> before = extractSwayHeadlessNames(outputsBeforeJson);
    const std::set<std::string> after = extractSwayHeadlessNames(outputsAfterJson);
    for (const std::string& name : after) {
        if (!before.contains(name)) return name;
    }
    if (!after.empty()) return *after.rbegin();
    return std::nullopt;
}

bool sendHyprlandCommand(std::string_view command, std::string& outReply, int timeoutMs) {
    outReply.clear();
    const std::string sockPath = resolveHyprlandSocketPath();
    if (sockPath.empty()) return false;
    const int fd = connectUnixSocket(sockPath, timeoutMs);
    if (fd < 0) return false;

    const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(command.data()),
                                         command.size());
    if (!writeAllFd(fd, bytes, timeoutMs)) {
        static_cast<void>(::close(fd));
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::array<char, 4096> buf{};
    while (outReply.size() < MAX_IPC_REPLY_BYTES) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n > 0) {
            outReply.append(buf.data(), static_cast<size_t>(n));
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(left, 1))) <= 0) break;
            continue;
        }
        break;
    }
    static_cast<void>(::close(fd));
    return !outReply.empty();
}

bool sendSwayIpc(uint32_t msgType, std::string_view payload, std::string& outReply, int timeoutMs) {
    outReply.clear();
    const std::string swaySock = envVar("SWAYSOCK");
    if (swaySock.empty()) return false;
    const int fd = connectUnixSocket(swaySock, timeoutMs);
    if (fd < 0) return false;

    const std::vector<uint8_t> framed = encodeSwayIpcMessage(msgType, payload);
    if (!writeAllFd(fd, framed, timeoutMs)) {
        static_cast<void>(::close(fd));
        return false;
    }

    std::array<uint8_t, SWAY_IPC_HEADER_SIZE> hdr{};
    if (!readExactFd(fd, hdr, timeoutMs)) {
        static_cast<void>(::close(fd));
        return false;
    }
    uint32_t respLen = 0U;
    uint32_t respType = 0U;
    if (!decodeSwayIpcHeader(hdr, respLen, respType) || respLen > MAX_IPC_REPLY_BYTES) {
        static_cast<void>(::close(fd));
        return false;
    }

    outReply.resize(respLen);
    bool ok = true;
    if (respLen > 0U) {
        ok = readExactFd(fd,
                         std::span<uint8_t>(reinterpret_cast<uint8_t*>(outReply.data()), respLen),
                         timeoutMs);
    }
    static_cast<void>(::close(fd));
    return ok;
}

LinuxVirtualDisplayPort::~LinuxVirtualDisplayPort() {
    try {
        LinuxVirtualDisplayPort::stopVirtualDisplay();
    } catch (...) {
        // Destructors must not throw; clear published PipeWire node id.
        activePipeWireNodeId_.store(0U, std::memory_order_release);
    }
}

LinuxCompositorProbe LinuxVirtualDisplayPort::gatherEnvironmentProbe() const {
    LinuxCompositorProbe probe;
    probe.xdgCurrentDesktop = envVar("XDG_CURRENT_DESKTOP");
    probe.xdgSessionType = envVar("XDG_SESSION_TYPE");
    probe.waylandDisplay = envVar("WAYLAND_DISPLAY");
    probe.hyprlandInstanceSignature = envVar("HYPRLAND_INSTANCE_SIGNATURE");
    probe.swaySock = envVar("SWAYSOCK");

    const GamescopeProbeInfo gs = probeGamescope();
    probe.gamescopeAvailable = gs.available;
    probe.gamescopeHdrSupported = gs.hdrSupported;

    if (!probe.waylandDisplay.empty()) {
        const WaylandImageCopyProbe wlProbe = probeWaylandExtImageCopyCapture();
        probe.extImageCopyCaptureSupported = wlProbe.supported;
    }
    probe.gamescopePipeWireNodeAvailable = PortalPipeWireCapture::discoverGamescopeNodeId() > 0U;

    DbusPrivateConnection bus;
    if (bus.connect(DBUS_BUS_SESSION_TYPE)) {
        probe.kwinScreenCastAvailable = bus.nameHasOwner(KWIN_BUS);
        probe.mutterScreenCastAvailable = bus.nameHasOwner(MUTTER_BUS);
        if (probe.kwinScreenCastAvailable) {
            // Probe real KWin version so Plasma 6.2+/6.6+ unlock real HDR10 and
            // high-refresh virtual outputs instead of hardcoding 6.0 / 60 Hz.
            probe.kwinVersionMajor = 6U;
            probe.kwinVersionMinor = 0U;
            uint32_t maj = 0U;
            uint32_t min = 0U;
            if (probeKwinVersion(maj, min)) {
                probe.kwinVersionMajor = maj;
                probe.kwinVersionMinor = min;
            }
            probe.kwinHdrSupported = (probe.kwinVersionMajor > 6U) ||
                                     (probe.kwinVersionMajor == 6U && probe.kwinVersionMinor >= 2U);
        }
        if (probe.mutterScreenCastAvailable) probe.mutterVersionMajor = 46U;

        if (const std::optional<uint32_t> sourceTypes = bus.getUint32Property(
                PORTAL_BUS, PORTAL_PATH, PORTAL_SCREENCAST_IFACE, "AvailableSourceTypes")) {
            probe.portalVirtualSupported = (*sourceTypes & PORTAL_SOURCE_VIRTUAL_BIT) != 0U;
        }
    }
    return probe;
}

LinuxVirtualDisplayDecision
LinuxVirtualDisplayPort::probeDecision(uint8_t clientIdentitySlot) const {
    return selectLinuxVirtualDisplay(gatherEnvironmentProbe(), clientIdentitySlot);
}

VirtualDisplayDriverInfo LinuxVirtualDisplayPort::probeDriver() {
    VirtualDisplayDriverInfo info;
    const LinuxVirtualDisplayDecision dec = probeDecision(1U);
    if (!dec.available || dec.driverId == VirtualDisplayDriverId::None) return info;

    info.id = dec.driverId;
    info.installed = true;
    info.versionState = DriverVersionState::Current;
    info.inDriverEncode = false;
    info.maxRefreshHz = dec.maxRefreshHz;
    return info;
}

bool LinuxVirtualDisplayPort::startHyprlandLocked(const LinuxVirtualDisplayDecision& decision,
                                                  const VirtualDisplayStartSpec& spec,
                                                  std::string& errorDetail) {
    const std::string outName = decision.virtualOutputName;
    const std::vector<std::string> cmds = buildHyprlandCreateCommands(
        outName, spec.mode.width, spec.mode.height, spec.mode.virtualRefreshHz, spec.mode.hdr10);
    for (const std::string& cmd : cmds) {
        std::string reply;
        if (!sendHyprlandCommand(cmd, reply)) {
            std::string cleanupReply;
            static_cast<void>(
                sendHyprlandCommand(buildHyprlandRemoveCommand(outName), cleanupReply));
            errorDetail = "Hyprland IPC command failed: " + cmd;
            return false;
        }
    }

    activeBackend_ = LinuxVDisplayBackend::HyprlandHeadless;
    activeOutputName_ = outName;
    activePipeWireNodeId_.store(0U, std::memory_order_release);
    state_.active = true;
    state_.driverId = VirtualDisplayDriverId::Hyprland;
    state_.displayId = formatLinuxDisplayId(outName);
    state_.width = spec.mode.width;
    state_.height = spec.mode.height;
    state_.refreshHz = spec.mode.virtualRefreshHz;
    state_.hdr10 = spec.mode.hdr10;
    return true;
}

bool LinuxVirtualDisplayPort::startSwayLocked(const VirtualDisplayStartSpec& spec,
                                              std::string& errorDetail) {
    std::string beforeJson;
    if (!sendSwayIpc(SWAY_IPC_GET_OUTPUTS, {}, beforeJson)) {
        errorDetail = "Sway IPC GET_OUTPUTS failed";
        return false;
    }

    std::string createReply;
    if (!sendSwayIpc(SWAY_IPC_RUN_COMMAND, "create_output", createReply)) {
        errorDetail = "Sway IPC create_output failed";
        return false;
    }

    std::string afterJson;
    if (!sendSwayIpc(SWAY_IPC_GET_OUTPUTS, {}, afterJson)) {
        errorDetail = "Sway IPC GET_OUTPUTS after create_output failed";
        return false;
    }
    const std::optional<std::string> created =
        parseSwayCreatedHeadlessOutput(beforeJson, afterJson);
    if (!created || created->empty()) {
        errorDetail = "Could not identify newly created Sway HEADLESS output";
        return false;
    }

    const uint32_t w = std::max(spec.mode.width, VDISPLAY_MIN_WIDTH);
    const uint32_t h = std::max(spec.mode.height, VDISPLAY_MIN_HEIGHT);
    const uint32_t hz = std::clamp(spec.mode.virtualRefreshHz, 30U, VDISPLAY_LINUX_HIGH_HZ);
    const std::string modeCmd = "output " + *created + " mode " + std::to_string(w) + "x" +
                                std::to_string(h) + "@" + std::to_string(hz) + "Hz enable";
    std::string modeReply;
    if (!sendSwayIpc(SWAY_IPC_RUN_COMMAND, modeCmd, modeReply)) {
        std::string unplugReply;
        static_cast<void>(
            sendSwayIpc(SWAY_IPC_RUN_COMMAND, "output " + *created + " unplug", unplugReply));
        errorDetail = "Sway IPC mode assignment failed for " + *created;
        return false;
    }

    activeBackend_ = LinuxVDisplayBackend::SwayHeadless;
    activeOutputName_ = *created;
    activePipeWireNodeId_.store(0U, std::memory_order_release);
    state_.active = true;
    state_.driverId = VirtualDisplayDriverId::Sway;
    state_.displayId = formatLinuxDisplayId(*created);
    state_.width = w;
    state_.height = h;
    state_.refreshHz = hz;
    state_.hdr10 = false;
    return true;
}

bool LinuxVirtualDisplayPort::startKWinLocked(const LinuxVirtualDisplayDecision& decision,
                                              const VirtualDisplayStartSpec& spec,
                                              std::string& errorDetail) {
    if (!dbus_.connect(DBUS_BUS_SESSION_TYPE)) {
        errorDetail = "Failed to connect to D-Bus session bus for KWin ScreenCast";
        return false;
    }
    const DbusApi& api = dbus_.api();
    const DbusMessageHandle req(&api,
                                api.msgNewMethodCall(KWIN_BUS, KWIN_SCREENCAST_PATH,
                                                     KWIN_SCREENCAST_IFACE, "StreamVirtualOutput"));
    if (!req) {
        dbus_.close();
        errorDetail = "Failed to construct KWin StreamVirtualOutput call";
        return false;
    }

    DBusIterBuf iter{};
    api.msgIterInitAppend(req.get(), &iter);
    const std::string name =
        decision.virtualOutputName.empty() ? std::string("Satellite") : decision.virtualOutputName;
    const auto w = static_cast<int32_t>(std::max(spec.mode.width, VDISPLAY_MIN_WIDTH));
    const auto h = static_cast<int32_t>(std::max(spec.mode.height, VDISPLAY_MIN_HEIGHT));
    const double scale = 1.0;
    const uint32_t pointerMode = spec.cursorSeparate ? 1U : 2U;
    constexpr int DBUS_TYPE_DOUBLE_CODE = static_cast<int>('d');
    if (!dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, name.c_str()) ||
        api.msgIterAppendBasic(&iter, DBUS_TYPE_INT32_CODE, &w) == 0U ||
        api.msgIterAppendBasic(&iter, DBUS_TYPE_INT32_CODE, &h) == 0U ||
        api.msgIterAppendBasic(&iter, DBUS_TYPE_DOUBLE_CODE, &scale) == 0U ||
        api.msgIterAppendBasic(&iter, DBUS_TYPE_UINT32_CODE, &pointerMode) == 0U) {
        dbus_.close();
        errorDetail = "Failed to marshal KWin StreamVirtualOutput arguments";
        return false;
    }

    const DbusMessageHandle reply = dbus_.call(req.get(), 4000);
    const std::string streamPath = readReplyObjectPath(api, reply.get());
    if (streamPath.empty()) {
        dbus_.close();
        errorDetail = "KWin StreamVirtualOutput did not return a stream object path";
        return false;
    }

    const std::string matchRule = "type='signal',interface='" + std::string(KWIN_STREAM_IFACE) +
                                  "',path='" + streamPath + "'";
    dbus_.addMatch(matchRule.c_str());
    const uint32_t nodeId =
        waitForNodeIdSignal(dbus_, KWIN_STREAM_IFACE, "Created", streamPath, 4000);
    if (nodeId == 0U) {
        dbus_.close();
        errorDetail = "Timed out waiting for KWin ScreenCastStream Created(nodeId)";
        return false;
    }

    dbusStreamPath_ = streamPath;
    activeBackend_ = LinuxVDisplayBackend::KWinScreenCast;
    activeOutputName_ = name;
    activePipeWireNodeId_.store(nodeId, std::memory_order_release);
    state_.active = true;
    state_.driverId = VirtualDisplayDriverId::KWin;
    state_.displayId = formatLinuxDisplayId(name);
    state_.width = static_cast<uint32_t>(w);
    state_.height = static_cast<uint32_t>(h);
    state_.refreshHz = std::min(spec.mode.virtualRefreshHz, decision.maxRefreshHz);
    state_.hdr10 = decision.hdr10Supported && spec.mode.hdr10;
    return true;
}

bool LinuxVirtualDisplayPort::startMutterLocked(const LinuxVirtualDisplayDecision& decision,
                                                const VirtualDisplayStartSpec& spec,
                                                std::string& errorDetail) {
    if (!dbus_.connect(DBUS_BUS_SESSION_TYPE)) {
        errorDetail = "Failed to connect to D-Bus session bus for Mutter ScreenCast";
        return false;
    }
    const DbusApi& api = dbus_.api();

    // 1. CreateSession(a{sv}) -> sessionPath
    std::string sessionPath;
    {
        const DbusMessageHandle req(
            &api, api.msgNewMethodCall(MUTTER_BUS, MUTTER_PATH, MUTTER_IFACE, "CreateSession"));
        if (!req) {
            dbus_.close();
            errorDetail = "Failed to construct Mutter CreateSession call";
            return false;
        }
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        if (api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict) == 0U ||
            api.msgIterCloseContainer(&iter, &dict) == 0U) {
            dbus_.close();
            errorDetail = "Failed to marshal Mutter CreateSession options";
            return false;
        }
        const DbusMessageHandle reply = dbus_.call(req.get(), 4000);
        sessionPath = readReplyObjectPath(api, reply.get());
        if (sessionPath.empty()) {
            dbus_.close();
            errorDetail = "Mutter CreateSession did not return a session path";
            return false;
        }
    }

    // 2. RecordVirtual(a{sv}) -> streamPath
    std::string streamPath;
    {
        const DbusMessageHandle req(&api,
                                    api.msgNewMethodCall(MUTTER_BUS, sessionPath.c_str(),
                                                         MUTTER_SESSION_IFACE, "RecordVirtual"));
        if (!req) {
            dbus_.close();
            errorDetail = "Failed to construct Mutter RecordVirtual call";
            return false;
        }
        DBusIterBuf iter{};
        DBusIterBuf dict{};
        api.msgIterInitAppend(req.get(), &iter);
        const uint32_t cursorMode = spec.cursorSeparate ? 2U : 1U;
        if (api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict) == 0U ||
            !dbusAppendDictUint32(api, dict, "cursor-mode", cursorMode) ||
            !dbusAppendDictBool(api, dict, "is-recording", true) ||
            api.msgIterCloseContainer(&iter, &dict) == 0U) {
            dbus_.close();
            errorDetail = "Failed to marshal Mutter RecordVirtual options";
            return false;
        }
        const DbusMessageHandle reply = dbus_.call(req.get(), 4000);
        streamPath = readReplyObjectPath(api, reply.get());
        if (streamPath.empty()) {
            dbus_.close();
            errorDetail = "Mutter RecordVirtual did not return a stream path";
            return false;
        }
    }

    // 3. Subscribe to PipeWireStreamAdded(u) before Start()
    const std::string matchRule = "type='signal',interface='" + std::string(MUTTER_STREAM_IFACE) +
                                  "',path='" + streamPath + "'";
    dbus_.addMatch(matchRule.c_str());

    {
        const DbusMessageHandle startReq(&api, api.msgNewMethodCall(MUTTER_BUS, sessionPath.c_str(),
                                                                    MUTTER_SESSION_IFACE, "Start"));
        if (!startReq || !dbus_.call(startReq.get(), 4000)) {
            dbus_.close();
            errorDetail = "Mutter ScreenCast Session.Start failed";
            return false;
        }
    }

    const uint32_t nodeId =
        waitForNodeIdSignal(dbus_, MUTTER_STREAM_IFACE, "PipeWireStreamAdded", streamPath, 4000);
    if (nodeId == 0U) {
        dbus_.close();
        errorDetail = "Timed out waiting for Mutter PipeWireStreamAdded";
        return false;
    }

    dbusSessionPath_ = sessionPath;
    dbusStreamPath_ = streamPath;
    activeBackend_ = LinuxVDisplayBackend::MutterScreenCast;
    activeOutputName_ =
        decision.virtualOutputName.empty() ? std::string("Satellite") : decision.virtualOutputName;
    activePipeWireNodeId_.store(nodeId, std::memory_order_release);
    state_.active = true;
    state_.driverId = VirtualDisplayDriverId::Mutter;
    state_.displayId = formatLinuxDisplayId(activeOutputName_);
    state_.width = spec.mode.width;
    state_.height = spec.mode.height;
    state_.refreshHz = std::min(spec.mode.virtualRefreshHz, decision.maxRefreshHz);
    state_.hdr10 = decision.hdr10Supported && spec.mode.hdr10;
    return true;
}

bool LinuxVirtualDisplayPort::startGamescopeLocked(const LinuxVirtualDisplayDecision& decision,
                                                   const VirtualDisplayStartSpec& spec,
                                                   std::string& errorDetail) {
    if (decision.captureExistingGamescope) {
        // Already running inside SteamOS / handheld gamescope-session: attach directly
        // to the live Gamescope PipeWire video source node instead of spawning a
        // broken nested empty headless gamescope instance.
        const uint32_t nodeId = PortalPipeWireCapture::discoverGamescopeNodeId();
        if (nodeId == 0U) {
            errorDetail = "Gamescope PipeWire video source node not found";
            return false;
        }
        activeBackend_ = LinuxVDisplayBackend::GamescopeHeadless;
        activeOutputName_ = "gamescope";
        activePipeWireNodeId_.store(nodeId, std::memory_order_release);
        state_.active = true;
        state_.driverId = VirtualDisplayDriverId::Gamescope;
        state_.displayId = formatLinuxDisplayId(activeOutputName_);
        state_.width = spec.mode.width;
        state_.height = spec.mode.height;
        state_.refreshHz = spec.mode.virtualRefreshHz;
        state_.hdr10 = decision.hdr10Supported && spec.mode.hdr10;
        return true;
    }

    GamescopeLaunchSpec gs;
    gs.width = spec.mode.width;
    gs.height = spec.mode.height;
    gs.refreshHz = spec.mode.virtualRefreshHz;
    gs.hdr10 = spec.mode.hdr10;
    if (!gamescope_.start(gs, errorDetail)) return false;

    activeBackend_ = LinuxVDisplayBackend::GamescopeHeadless;
    activeOutputName_ = "Satellite-Gamescope";
    activePipeWireNodeId_.store(0U, std::memory_order_release);
    state_.active = true;
    state_.driverId = VirtualDisplayDriverId::Gamescope;
    state_.displayId = formatLinuxDisplayId(activeOutputName_);
    state_.width = gs.width;
    state_.height = gs.height;
    state_.refreshHz = gs.refreshHz;
    state_.hdr10 = gs.hdr10;
    return true;
}

void LinuxVirtualDisplayPort::stopActiveLocked() {
    switch (activeBackend_) {
    case LinuxVDisplayBackend::HyprlandHeadless:
        if (!activeOutputName_.empty()) {
            std::string ignored;
            static_cast<void>(
                sendHyprlandCommand(buildHyprlandRemoveCommand(activeOutputName_), ignored));
        }
        break;
    case LinuxVDisplayBackend::SwayHeadless:
        if (!activeOutputName_.empty()) {
            std::string ignored;
            static_cast<void>(sendSwayIpc(SWAY_IPC_RUN_COMMAND,
                                          "output " + activeOutputName_ + " unplug", ignored));
        }
        break;
    case LinuxVDisplayBackend::KWinScreenCast:
        if (dbus_.connected() && !dbusStreamPath_.empty()) {
            const DbusApi& api = dbus_.api();
            const DbusMessageHandle req(&api,
                                        api.msgNewMethodCall(KWIN_BUS, dbusStreamPath_.c_str(),
                                                             KWIN_STREAM_IFACE, "Close"));
            if (req) static_cast<void>(dbus_.call(req.get(), 1000));
        }
        dbus_.close();
        break;
    case LinuxVDisplayBackend::MutterScreenCast:
        if (dbus_.connected() && !dbusSessionPath_.empty()) {
            const DbusApi& api = dbus_.api();
            const DbusMessageHandle req(&api,
                                        api.msgNewMethodCall(MUTTER_BUS, dbusSessionPath_.c_str(),
                                                             MUTTER_SESSION_IFACE, "Stop"));
            if (req) static_cast<void>(dbus_.call(req.get(), 1000));
        }
        dbus_.close();
        break;
    case LinuxVDisplayBackend::GamescopeHeadless:
        gamescope_.stop();
        break;
    case LinuxVDisplayBackend::PortalVirtual:
    case LinuxVDisplayBackend::None:
        dbus_.close();
        break;
    }

    dbusStreamPath_.clear();
    dbusSessionPath_.clear();
    activeOutputName_.clear();
    activeBackend_ = LinuxVDisplayBackend::None;
    activePipeWireNodeId_.store(0U, std::memory_order_release);
    state_ = {};
}

VirtualDisplayState
LinuxVirtualDisplayPort::startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                             std::string& errorDetail) {
    errorDetail.clear();
    const LinuxVirtualDisplayDecision decision = probeDecision(spec.clientIdentitySlot);
    if (!decision.available) {
        errorDetail = "No Linux compositor virtual output or gamescope host available";
        return {};
    }

    const std::lock_guard<TrackedMutex> lock(mtx_);
    stopActiveLocked();

    bool ok = false;
    switch (decision.backend) {
    case LinuxVDisplayBackend::HyprlandHeadless:
        ok = startHyprlandLocked(decision, spec, errorDetail);
        break;
    case LinuxVDisplayBackend::SwayHeadless:
        ok = startSwayLocked(spec, errorDetail);
        break;
    case LinuxVDisplayBackend::KWinScreenCast:
        ok = startKWinLocked(decision, spec, errorDetail);
        break;
    case LinuxVDisplayBackend::MutterScreenCast:
        ok = startMutterLocked(decision, spec, errorDetail);
        break;
    case LinuxVDisplayBackend::GamescopeHeadless:
        ok = startGamescopeLocked(decision, spec, errorDetail);
        break;
    case LinuxVDisplayBackend::PortalVirtual:
        errorDetail = "Portal virtual output is managed via PortalPipeWireCapture";
        break;
    case LinuxVDisplayBackend::None:
        errorDetail = "No virtual display backend available";
        break;
    }
    return ok ? state_ : VirtualDisplayState{};
}

void LinuxVirtualDisplayPort::stopVirtualDisplay() {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    stopActiveLocked();
}

VirtualDisplayState LinuxVirtualDisplayPort::currentState() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    return state_;
}

std::string LinuxVirtualDisplayPort::activeOutputName() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    return activeOutputName_;
}

} // namespace satellite::screen::linuxos
