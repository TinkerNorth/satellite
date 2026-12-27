// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_gamescope_host.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <string_view>
#include <thread>

namespace satellite::screen::linuxos {

namespace {

// Search only fixed trusted system binary directories so PATH manipulation
// cannot redirect execv() to an untrusted binary.
const char* findTrustedGamescopePath() noexcept {
    static constexpr std::array<const char*, 5> CANDIDATES = {
        "/usr/bin/gamescope",  "/usr/local/bin/gamescope",
        "/bin/gamescope",      "/run/current-system/sw/bin/gamescope",
        "/snap/bin/gamescope",
    };
    for (const char* const candidate : CANDIDATES) {
        if (::access(candidate, X_OK) == 0) return candidate;
    }
    return nullptr;
}

} // namespace

std::vector<std::string> buildGamescopeArgv(const GamescopeLaunchSpec& spec) {
    const uint32_t w = std::max(spec.width, 640U);
    const uint32_t h = std::max(spec.height, 360U);
    const uint32_t hz = std::clamp(spec.refreshHz, 30U, 500U);

    std::vector<std::string> argv;
    argv.reserve(12U + spec.appCommand.size());
    argv.emplace_back("gamescope");
    argv.emplace_back("--headless");
    argv.emplace_back("-W");
    argv.push_back(std::to_string(w));
    argv.emplace_back("-H");
    argv.push_back(std::to_string(h));
    argv.emplace_back("-r");
    argv.push_back(std::to_string(hz));
    if (spec.hdr10) argv.emplace_back("--hdr-enabled");
    if (spec.adaptiveSync) argv.emplace_back("--adaptive-sync");
    if (!spec.appCommand.empty()) {
        argv.emplace_back("--");
        for (const std::string& arg : spec.appCommand) argv.push_back(arg);
    }
    return argv;
}

GamescopeProbeInfo probeGamescope() {
    GamescopeProbeInfo out;
    const char* const trusted = findTrustedGamescopePath();
    if (trusted != nullptr) {
        out.executablePath = trusted;
        out.available = true;
    }
    // Modern gamescope (>= 3.14) ships --hdr-enabled on Linux DRM/Vulkan stacks.
    out.hdrSupported = out.available;
    return out;
}

LinuxGamescopeHost::~LinuxGamescopeHost() { stop(); }

bool LinuxGamescopeHost::start(const GamescopeLaunchSpec& spec, std::string& errorDetail) {
    stop();
    errorDetail.clear();
    const char* const trustedExecPath = findTrustedGamescopePath();
    if (trustedExecPath == nullptr) {
        errorDetail = "gamescope binary not found in standard system directories";
        return false;
    }

    std::vector<std::string> argvStrings = buildGamescopeArgv(spec);
    argvStrings[0] = trustedExecPath;
    std::vector<char*> execArgv;
    execArgv.reserve(argvStrings.size() + 1U);
    for (std::string& s : argvStrings) execArgv.push_back(s.data());
    execArgv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        errorDetail = "fork() failed while launching gamescope";
        return false;
    }
    if (pid == 0) {
        // Ensure gamescope terminates automatically if Satellite crashes/SIGKILLs.
        static_cast<void>(::prctl(PR_SET_PDEATHSIG, SIGTERM));
        const int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            static_cast<void>(::dup2(devNull, STDIN_FILENO));
            static_cast<void>(::dup2(devNull, STDOUT_FILENO));
            static_cast<void>(::dup2(devNull, STDERR_FILENO));
            if (devNull > STDERR_FILENO) static_cast<void>(::close(devNull));
        }
        static_cast<void>(::execv(trustedExecPath, execArgv.data()));
        ::_exit(127);
    }

    childPid_ = static_cast<int64_t>(pid);
    // Give the child a brief window to catch immediate exec/flag failures.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    int status = 0;
    const pid_t reaped = ::waitpid(pid, &status, WNOHANG);
    if (reaped == pid) {
        childPid_ = -1;
        errorDetail = "gamescope exited immediately after launch";
        return false;
    }
    return true;
}

void LinuxGamescopeHost::stop() noexcept {
    if (childPid_ <= 0) return;
    const auto pid = static_cast<pid_t>(childPid_);
    static_cast<void>(::kill(pid, SIGTERM));

    int status = 0;
    bool exited = false;
    for (int i = 0; i < 20; ++i) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid || (got < 0 && errno == ECHILD)) {
            exited = true;
            break;
        }
        const struct timespec pause{0, 25'000'000L};
        static_cast<void>(::nanosleep(&pause, nullptr));
    }
    if (!exited) {
        static_cast<void>(::kill(pid, SIGKILL));
        static_cast<void>(::waitpid(pid, &status, 0));
    }
    childPid_ = -1;
}

bool LinuxGamescopeHost::isRunning() const noexcept {
    if (childPid_ <= 0) return false;
    const auto pid = static_cast<pid_t>(childPid_);
    int status = 0;
    const pid_t got = ::waitpid(pid, &status, WNOHANG);
    return got == 0;
}

} // namespace satellite::screen::linuxos
