// SPDX-License-Identifier: LGPL-3.0-or-later

// Supervised headless `gamescope` session fallback for headless Linux gaming
// hosts or isolated fullscreen apps when no compositor virtual output is
// available. Uses fork/execvp + PR_SET_PDEATHSIG(SIGTERM) with zero shell
// invocation so crashed Satellite sessions never leak orphaned gamescope procs.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace satellite::screen::linuxos {

struct GamescopeProbeInfo {
    bool available = false;
    bool hdrSupported = false;
    std::string executablePath;
};

struct GamescopeLaunchSpec {
    uint32_t width = 1920U;
    uint32_t height = 1080U;
    uint32_t refreshHz = 60U;
    bool hdr10 = false;
    bool adaptiveSync = false;
    std::vector<std::string> appCommand;
};

// Pure argv builder (unit-testable without spawning processes).
std::vector<std::string> buildGamescopeArgv(const GamescopeLaunchSpec& spec);

// Searches PATH for an executable `gamescope` binary without invoking a shell.
GamescopeProbeInfo probeGamescope();

class LinuxGamescopeHost {
  public:
    LinuxGamescopeHost() = default;
    ~LinuxGamescopeHost();
    LinuxGamescopeHost(const LinuxGamescopeHost&) = delete;
    LinuxGamescopeHost& operator=(const LinuxGamescopeHost&) = delete;

    bool start(const GamescopeLaunchSpec& spec, std::string& errorDetail);
    void stop() noexcept;
    bool isRunning() const noexcept;
    int64_t childPid() const noexcept { return childPid_; }

  private:
    int64_t childPid_ = -1;
};

} // namespace satellite::screen::linuxos
