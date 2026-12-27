// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_display_topology.h"

#include "core/json.h"
#include "core/screen/display_strategy_policy.h"

#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace satellite::screen::linuxos {

namespace {

int64_t unixNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string trustedStateHomeDir() {
    struct passwd pw{};
    struct passwd* result = nullptr;
    std::array<char, 4096> buf{};
    if (::getpwuid_r(::getuid(), &pw, buf.data(), buf.size(), &result) == 0 && result != nullptr &&
        result->pw_dir != nullptr && result->pw_dir[0] == '/') {
        return std::string(result->pw_dir) + "/.local/state";
    }
    return "/tmp";
}

bool isVirtualOutputName(std::string_view name, std::string_view activeVirtualName) noexcept {
    if (!activeVirtualName.empty() && name == activeVirtualName) return true;
    return name.starts_with("SAT-VD-") || name.starts_with("HEADLESS-") ||
           name == "Satellite-Gamescope";
}

bool runCommandNoShell(const std::vector<std::string>& args) {
    if (args.empty()) return false;
    std::vector<char*> argv;
    argv.reserve(args.size() + 1U);
    std::vector<std::string> copy = args;
    for (std::string& s : copy) argv.push_back(s.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            static_cast<void>(::dup2(devNull, STDIN_FILENO));
            static_cast<void>(::dup2(devNull, STDOUT_FILENO));
            static_cast<void>(::dup2(devNull, STDERR_FILENO));
            if (devNull > STDERR_FILENO) static_cast<void>(::close(devNull));
        }
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }

    int status = 0;
    pid_t waited = -1;
    do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::vector<JournalDisplayOutput> queryDrmSysfsOutputs() {
    std::vector<JournalDisplayOutput> out;
    std::error_code ec;
    const std::filesystem::path drmDir("/sys/class/drm");
    if (!std::filesystem::exists(drmDir, ec)) return out;

    for (const auto& entry : std::filesystem::directory_iterator(drmDir, ec)) {
        const std::string rawName = entry.path().filename().string();
        if (!rawName.starts_with("card")) continue;
        const size_t dash = rawName.find('-');
        if (dash == std::string::npos || dash + 1U >= rawName.size()) continue;

        std::ifstream statusFile(entry.path() / "status");
        std::string status;
        if (!std::getline(statusFile, status) || status != "connected") continue;

        JournalDisplayOutput item;
        item.name = rawName.substr(dash + 1U);
        item.id = formatLinuxDisplayId(item.name);
        item.enabled = true;
        item.primary = out.empty();
        item.isVirtual = isVirtualOutputName(item.name, {});
        item.width = 1920U;
        item.height = 1080U;
        item.refreshHz = 60U;

        std::ifstream modesFile(entry.path() / "modes");
        std::string firstMode;
        if (std::getline(modesFile, firstMode)) {
            const size_t xPos = firstMode.find('x');
            if (xPos != std::string::npos) {
                uint32_t w = 0U;
                uint32_t h = 0U;
                const auto r1 = std::from_chars(firstMode.data(), firstMode.data() + xPos, w);
                const auto r2 = std::from_chars(firstMode.data() + xPos + 1U,
                                                firstMode.data() + firstMode.size(), h);
                if (r1.ec == std::errc{} && r2.ec == std::errc{} && w >= 64U && h >= 64U) {
                    item.width = w - (w % 2U);
                    item.height = h - (h % 2U);
                }
            }
        }
        out.push_back(std::move(item));
    }
    return out;
}

std::string formatScaleString(uint32_t scaleMilli) {
    const double s = static_cast<double>(scaleMilli > 0U ? scaleMilli : 1000U) / 1000.0;
    std::ostringstream oss;
    oss.precision(2);
    oss << std::fixed << s;
    return oss.str();
}

} // namespace

std::vector<JournalDisplayOutput> parseHyprlandMonitorsJson(std::string_view jsonText) {
    std::vector<JournalDisplayOutput> out;
    const nlohmann::json parsed =
        nlohmann::json::parse(jsonText, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) return out;

    for (const nlohmann::json& m : parsed) {
        if (!m.is_object()) continue;
        const std::string name = m.value("name", std::string());
        if (name.empty()) continue;

        JournalDisplayOutput item;
        item.name = name;
        item.id = formatLinuxDisplayId(name);
        item.enabled = !m.value("disabled", false);
        item.primary = m.value("focused", false);
        item.isVirtual = isVirtualOutputName(name, {});
        item.width = m.value("width", 0U);
        item.height = m.value("height", 0U);
        const double rate = m.value("refreshRate", 60.0);
        item.refreshHz =
            (rate > 1.0 && rate <= 1000.0) ? static_cast<uint32_t>(std::lround(rate)) : 60U;
        item.posX = m.value("x", 0);
        item.posY = m.value("y", 0);
        const double scale = m.value("scale", 1.0);
        item.scaleMilli = (scale > 0.1 && scale <= 8.0)
                              ? static_cast<uint32_t>(std::lround(scale * 1000.0))
                              : 1000U;
        item.rotation = m.value("transform", 0U);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<JournalDisplayOutput> parseSwayOutputsJson(std::string_view jsonText) {
    std::vector<JournalDisplayOutput> out;
    const nlohmann::json parsed =
        nlohmann::json::parse(jsonText, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) return out;

    for (const nlohmann::json& o : parsed) {
        if (!o.is_object()) continue;
        const std::string name = o.value("name", std::string());
        if (name.empty()) continue;

        JournalDisplayOutput item;
        item.name = name;
        item.id = formatLinuxDisplayId(name);
        item.enabled = o.value("active", false);
        item.primary = o.value("focused", false);
        item.isVirtual = isVirtualOutputName(name, {});

        const auto modeIt = o.find("current_mode");
        if (modeIt != o.end() && modeIt->is_object()) {
            item.width = modeIt->value("width", 0U);
            item.height = modeIt->value("height", 0U);
            const uint32_t refreshMHz = modeIt->value("refresh", 60000U);
            item.refreshHz = refreshMHz >= 1000U ? (refreshMHz + 500U) / 1000U : 60U;
        }
        const auto rectIt = o.find("rect");
        if (rectIt != o.end() && rectIt->is_object()) {
            item.posX = rectIt->value("x", 0);
            item.posY = rectIt->value("y", 0);
            if (item.width == 0U) item.width = rectIt->value("width", 0U);
            if (item.height == 0U) item.height = rectIt->value("height", 0U);
        }
        const double scale = o.value("scale", 1.0);
        item.scaleMilli = (scale > 0.1 && scale <= 8.0)
                              ? static_cast<uint32_t>(std::lround(scale * 1000.0))
                              : 1000U;
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<DisplayDescriptor>
descriptorsFromLinuxOutputs(const std::vector<JournalDisplayOutput>& outputs,
                            std::string_view activeVirtualOutputName) {
    std::vector<DisplayDescriptor> out;
    out.reserve(outputs.size());
    size_t index = 0U;
    bool sawPrimary = false;
    for (const JournalDisplayOutput& o : outputs) {
        if (!o.enabled) continue;
        ++index;
        DisplayDescriptor d;
        d.id = o.id.empty() ? formatLinuxDisplayId(o.name) : o.id;
        d.label = "Display " + std::to_string(index);
        d.friendlyName = o.name.empty() ? d.label : o.name;
        d.width = o.width - (o.width % 2U);
        d.height = o.height - (o.height % 2U);
        d.refreshHz = o.refreshHz > 0U ? o.refreshHz : 60U;
        d.isVirtual = o.isVirtual || isVirtualOutputName(o.name, activeVirtualOutputName);
        d.primary = o.primary && !sawPrimary;
        if (d.primary) sawPrimary = true;
        out.push_back(std::move(d));
    }
    if (!sawPrimary && !out.empty()) out[0].primary = true;
    return out;
}

bool atomicWritePosixFile(const std::string& path, std::string_view content) {
    if (path.empty() || path.front() != '/' || path.find("..") != std::string::npos) return false;
    std::error_code ec;
    const std::filesystem::path target(path);
    const std::filesystem::path parent = target.parent_path();
    if (!parent.empty()) { std::filesystem::create_directories(parent, ec); }

    const std::string tmpPath = path + ".tmp";
    if (tmpPath.find("..") != std::string::npos) return false;
    const int fd =
        ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;

    size_t written = 0U;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        static_cast<void>(::close(fd));
        static_cast<void>(::unlink(tmpPath.c_str()));
        return false;
    }

    const bool synced = (::fsync(fd) == 0);
    const bool closed = (::close(fd) == 0);
    if (!synced || !closed) {
        static_cast<void>(::unlink(tmpPath.c_str()));
        return false;
    }
    if (::rename(tmpPath.c_str(), path.c_str()) != 0) {
        static_cast<void>(::unlink(tmpPath.c_str()));
        return false;
    }

    if (!parent.empty()) {
        const int dirFd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirFd >= 0) {
            static_cast<void>(::fsync(dirFd));
            static_cast<void>(::close(dirFd));
        }
    }
    return true;
}

bool readPosixFile(const std::string& path, std::string& outContent) {
    outContent.clear();
    if (path.empty() || path.front() != '/' || path.find("..") != std::string::npos) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream oss;
    oss << f.rdbuf();
    outContent = oss.str();
    return true;
}

std::string defaultLinuxTopologyJournalPath() {
    return trustedStateHomeDir() + "/satellite/display_topology_journal.json";
}

LinuxDisplayTopologyPort::LinuxDisplayTopologyPort(
    std::shared_ptr<LinuxVirtualDisplayPort> vdisplay, std::string journalPathOverride)
    : vdisplay_(std::move(vdisplay)),
      journalPath_(journalPathOverride.empty() ? defaultLinuxTopologyJournalPath()
                                               : std::move(journalPathOverride)) {}

LinuxDisplayTopologyPort::~LinuxDisplayTopologyPort() {
    try {
        if (physicalBlanked_.load(std::memory_order_acquire)) {
            std::string err;
            static_cast<void>(restorePhysicalMonitors(err));
        }
    } catch (...) {
        // Destructors must not throw; clear blanked state so shutdown never stalls.
        physicalBlanked_.store(false, std::memory_order_release);
    }
}

std::string LinuxDisplayTopologyPort::currentBootId() {
    std::string bootId;
    if (readPosixFile("/proc/sys/kernel/random/boot_id", bootId)) {
        while (!bootId.empty() && (bootId.back() == '\n' || bootId.back() == '\r')) {
            bootId.pop_back();
        }
        if (!bootId.empty()) return bootId;
    }
    return "linux-boot-unknown";
}

bool LinuxDisplayTopologyPort::isPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    const int rc = ::kill(static_cast<pid_t>(pid), 0);
    return rc == 0 || errno == EPERM;
}

std::vector<JournalDisplayOutput> LinuxDisplayTopologyPort::queryCurrentOutputs() const {
    const LinuxVirtualDisplayDecision dec =
        vdisplay_ ? vdisplay_->probeDecision(1U) : LinuxVirtualDisplayDecision{};

    if (dec.compositor == LinuxCompositor::Hyprland) {
        std::string reply;
        if (sendHyprlandCommand("j/monitors", reply)) {
            std::vector<JournalDisplayOutput> parsed = parseHyprlandMonitorsJson(reply);
            if (!parsed.empty()) return parsed;
        }
    } else if (dec.compositor == LinuxCompositor::Sway) {
        std::string reply;
        if (sendSwayIpc(SWAY_IPC_GET_OUTPUTS, {}, reply)) {
            std::vector<JournalDisplayOutput> parsed = parseSwayOutputsJson(reply);
            if (!parsed.empty()) return parsed;
        }
    }
    return queryDrmSysfsOutputs();
}

std::vector<DisplayDescriptor> LinuxDisplayTopologyPort::listDisplays() {
    const std::string activeVirt = vdisplay_ ? vdisplay_->activeOutputName() : std::string();
    return descriptorsFromLinuxOutputs(queryCurrentOutputs(), activeVirt);
}

std::optional<std::string>
LinuxDisplayTopologyPort::resolveOutputName(std::string_view opaqueDisplayId) const {
    if (opaqueDisplayId.empty()) return std::nullopt;
    const std::vector<JournalDisplayOutput> outputs = queryCurrentOutputs();
    for (const JournalDisplayOutput& o : outputs) {
        if (o.id == opaqueDisplayId || o.name == opaqueDisplayId) return o.name;
    }
    return std::nullopt;
}

bool LinuxDisplayTopologyPort::supportsBlankingPhysical() const noexcept {
    if (!vdisplay_) return false;
    try {
        return vdisplay_->probeDecision(1U).blankPhysicalSupported;
    } catch (...) { return false; }
}

bool LinuxDisplayTopologyPort::applyDisableOutput(LinuxCompositor compositor,
                                                  const JournalDisplayOutput& out) {
    if (out.name.empty()) return false;
    switch (compositor) {
    case LinuxCompositor::Hyprland: {
        std::string reply;
        return sendHyprlandCommand("keyword monitor " + out.name + ",disable", reply);
    }
    case LinuxCompositor::Sway: {
        std::string reply;
        return sendSwayIpc(SWAY_IPC_RUN_COMMAND, "output " + out.name + " disable", reply);
    }
    case LinuxCompositor::KWin:
        return runCommandNoShell({"kscreen-doctor", "output." + out.name + ".disable"});
    case LinuxCompositor::X11:
        return runCommandNoShell({"xrandr", "--output", out.name, "--off"});
    case LinuxCompositor::Mutter:
    case LinuxCompositor::Gamescope:
    case LinuxCompositor::Unknown:
        return false;
    }
    return false;
}

bool LinuxDisplayTopologyPort::applyRestoreOutput(LinuxCompositor compositor,
                                                  const JournalDisplayOutput& out) {
    if (out.name.empty()) return false;
    const uint32_t w = out.width >= 640U ? out.width : 1920U;
    const uint32_t h = out.height >= 360U ? out.height : 1080U;
    const uint32_t hz = out.refreshHz > 0U ? out.refreshHz : 60U;
    const std::string scaleStr = formatScaleString(out.scaleMilli);

    switch (compositor) {
    case LinuxCompositor::Hyprland: {
        std::string reply;
        const std::string cmd = "keyword monitor " + out.name + "," + std::to_string(w) + "x" +
                                std::to_string(h) + "@" + std::to_string(hz) + "," +
                                std::to_string(out.posX) + "x" + std::to_string(out.posY) + "," +
                                scaleStr;
        return sendHyprlandCommand(cmd, reply);
    }
    case LinuxCompositor::Sway: {
        std::string reply;
        const std::string cmd = "output " + out.name + " enable mode " + std::to_string(w) + "x" +
                                std::to_string(h) + "@" + std::to_string(hz) + "Hz pos " +
                                std::to_string(out.posX) + " " + std::to_string(out.posY) +
                                " scale " + scaleStr;
        return sendSwayIpc(SWAY_IPC_RUN_COMMAND, cmd, reply);
    }
    case LinuxCompositor::KWin:
        return runCommandNoShell({"kscreen-doctor", "output." + out.name + ".enable"});
    case LinuxCompositor::X11:
        return runCommandNoShell({"xrandr", "--output", out.name, "--auto"});
    case LinuxCompositor::Mutter:
    case LinuxCompositor::Gamescope:
    case LinuxCompositor::Unknown:
        return false;
    }
    return false;
}

bool LinuxDisplayTopologyPort::blankPhysicalMonitors(const std::string& virtualDisplayId,
                                                     std::string& errorDetail) {
    errorDetail.clear();
    const uint64_t frames = virtualFramesDelivered_.load(std::memory_order_acquire);
    const bool supported = supportsBlankingPhysical();
    const bool virtLive = !virtualDisplayId.empty();
    if (!canBlankPhysicalMonitors(true, supported, true, virtLive, frames)) {
        errorDetail = "Refused to blank physical monitors before virtual display delivered >= 1 "
                      "composed frame";
        return false;
    }

    const std::lock_guard<TrackedMutex> lock(mtx_);
    if (physicalBlanked_.load(std::memory_order_acquire)) return true;

    const LinuxVirtualDisplayDecision dec =
        vdisplay_ ? vdisplay_->probeDecision(1U) : LinuxVirtualDisplayDecision{};
    const std::string activeVirtName = vdisplay_ ? vdisplay_->activeOutputName() : std::string();

    std::vector<JournalDisplayOutput> snapshot = queryCurrentOutputs();
    for (JournalDisplayOutput& item : snapshot) {
        if (item.id == virtualDisplayId || isVirtualOutputName(item.name, activeVirtName)) {
            item.isVirtual = true;
        }
    }
    if (!topologyHasActivePhysicalOutput(snapshot)) {
        errorDetail = "No active physical displays found to snapshot before blanking";
        return false;
    }

    // Layer-2 strict ordering: write & fsync dirty journal BEFORE mutating display topology.
    DisplayTopologyJournal journal;
    journal.version = TOPOLOGY_JOURNAL_VERSION;
    journal.dirty = true;
    journal.ownerPid = static_cast<uint64_t>(::getpid());
    journal.bootId = currentBootId();
    journal.startedAtMs = unixNowMs();
    journal.platform = "linux";
    journal.outputs = snapshot;

    const std::string serialized = serializeDisplayTopologyJournal(journal);
    if (!atomicWritePosixFile(journalPath_, serialized)) {
        errorDetail = "Failed to persist atomic pre-blank display topology journal";
        return false;
    }

    bool anyDisabled = false;
    for (const JournalDisplayOutput& out : snapshot) {
        if (out.isVirtual || !out.enabled) continue;
        if (applyDisableOutput(dec.compositor, out)) anyDisabled = true;
    }

    if (!anyDisabled) {
        journal.dirty = false;
        static_cast<void>(
            atomicWritePosixFile(journalPath_, serializeDisplayTopologyJournal(journal)));
        errorDetail = "Compositor did not accept physical output blanking command";
        return false;
    }

    savedJournal_ = std::move(journal);
    blankedCompositor_ = dec.compositor;
    physicalBlanked_.store(true, std::memory_order_release);
    return true;
}

bool LinuxDisplayTopologyPort::restorePhysicalMonitors(std::string& errorDetail) {
    errorDetail.clear();
    const std::lock_guard<TrackedMutex> lock(mtx_);

    DisplayTopologyJournal toReplay = savedJournal_;
    if (toReplay.outputs.empty()) {
        std::string raw;
        if (readPosixFile(journalPath_, raw)) {
            if (const std::optional<DisplayTopologyJournal> parsed =
                    parseDisplayTopologyJournal(raw)) {
                toReplay = *parsed;
            }
        }
    }

    LinuxCompositor comp = blankedCompositor_;
    if (comp == LinuxCompositor::Unknown && vdisplay_) {
        comp = vdisplay_->probeDecision(1U).compositor;
    }

    bool allRestored = true;
    for (const JournalDisplayOutput& out : toReplay.outputs) {
        if (out.isVirtual || !out.enabled) continue;
        if (!applyRestoreOutput(comp, out)) allRestored = false;
    }

    toReplay.dirty = false;
    if (!toReplay.outputs.empty()) {
        static_cast<void>(
            atomicWritePosixFile(journalPath_, serializeDisplayTopologyJournal(toReplay)));
    }
    savedJournal_ = {};
    physicalBlanked_.store(false, std::memory_order_release);
    if (!allRestored) {
        errorDetail = "One or more physical monitors could not be restored via compositor IPC";
    }
    return allRestored;
}

bool LinuxDisplayTopologyPort::recoverFromDirtyJournalOnStartup(std::string& errorDetail) {
    errorDetail.clear();
    std::string raw;
    if (!readPosixFile(journalPath_, raw)) return true;

    const std::optional<DisplayTopologyJournal> parsed = parseDisplayTopologyJournal(raw);
    if (!parsed) return true;

    const auto selfPid = static_cast<uint64_t>(::getpid());
    const bool ownerAlive = isPidAlive(parsed->ownerPid);
    const std::string bootId = currentBootId();
    if (!shouldReplayDisplayJournal(*parsed, selfPid, ownerAlive, bootId)) return true;

    const std::lock_guard<TrackedMutex> lock(mtx_);
    LinuxCompositor comp =
        vdisplay_ ? vdisplay_->probeDecision(1U).compositor : LinuxCompositor::Unknown;
    bool allOk = true;
    for (const JournalDisplayOutput& out : parsed->outputs) {
        if (out.isVirtual || !out.enabled) continue;
        if (!applyRestoreOutput(comp, out)) allOk = false;
    }

    DisplayTopologyJournal cleared = *parsed;
    cleared.dirty = false;
    static_cast<void>(atomicWritePosixFile(journalPath_, serializeDisplayTopologyJournal(cleared)));
    physicalBlanked_.store(false, std::memory_order_release);
    if (!allOk) {
        errorDetail = "Dirty Linux display topology journal replay reported a partial error";
    }
    return allOk;
}

} // namespace satellite::screen::linuxos
