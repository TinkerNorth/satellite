// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure application launch, close grace / force-close escalation (D-96), and
// launcher-handoff exit grace / onGameExit (D-99) sub-domain for ScreenDomain.
#pragma once

#include "core/screen/screen_convergence_plan.h"
#include "core/screen/screen_domain_types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>

namespace satellite::screen {

class AppSessionState {
  public:
    explicit AppSessionState(uint64_t closeWaitUs = APP_CLOSE_WAIT_US) noexcept;

    void setOnGameExit(OnGameExit mode) noexcept { onGameExit_ = mode; }
    OnGameExit onGameExit() const noexcept { return onGameExit_; }
    void setExitGraceUs(uint64_t graceUs) noexcept { exitGraceUs_ = graceUs; }
    void setLauncherApp(std::optional<AppRef> app) noexcept { launcherApp_ = app; }

    bool isInstalled(AppRef app) const noexcept { return app < MAX_APPS && apps_[app].installed; }
    bool isRunning(AppRef app) const noexcept { return app < MAX_APPS && apps_[app].running; }

    const AppPresences& apps() const noexcept { return apps_; }
    const AppFlags& closingApps() const noexcept { return closing_; }
    const AppCloseStates& closeStates() const noexcept { return closeState_; }
    std::optional<AppRef> currentApp() const noexcept { return currentApp_; }
    bool appStarting() const noexcept { return appStarting_; }

    void setCurrentAppIfEmpty(AppRef app) noexcept {
        if (!currentApp_) { currentApp_ = app; }
    }
    void clearDesktopIfIdle() noexcept {
        if (currentApp_ == DESKTOP_APP) { currentApp_.reset(); }
    }
    void resetCurrentApp() noexcept {
        currentApp_.reset();
        appStarting_ = false;
    }

    void makeCurrentApp(AppRef app, uint64_t nowUs, DomainEffects& effects);

    // Begins graceful or forced close on an authorized, installed, non-desktop app.
    // Returns true if state changed and epoch should bump.
    struct CloseResultFlags {
        bool changed = false;
        bool cancelledStartingApp = false;
    };
    CloseResultFlags beginClose(AppRef app, uint64_t nowUs, bool force, DomainEffects& effects);

    // Updates app presences; invokes `onExitEndStreams(exitedApp)` if the current
    // app exited and policy demands ending app-tied streams. Returns true if state changed.
    using ExitEndStreamsFn = std::function<bool(std::optional<AppRef> exitedApp)>;
    bool onAppsUpdated(const AppPresences& apps, uint32_t revision, DomainEffects& effects,
                       const ExitEndStreamsFn& onExitEndStreams);

    // Returns true if `app` was the starting app and was aborted.
    bool onAppStartFailed(AppRef app) noexcept;

    // Immediate refusal moves Closing -> StillRunning without waiting closeWaitUs_.
    bool onAppCloseRefused(AppRef app) noexcept;

    // Advances launch timeout, exit grace, and close deadlines. Returns true if state changed.
    bool onTick(uint64_t nowUs, DomainEffects& effects, const ExitEndStreamsFn& onExitEndStreams);

    std::optional<uint64_t> nextDueUs() const noexcept;
    bool namesApp(AppRef app) const noexcept;

  private:
    void handleAppExited(uint64_t nowUs, bool userClosed, DomainEffects& effects,
                         const ExitEndStreamsFn& onExitEndStreams);

    uint64_t closeWaitUs_ = APP_CLOSE_WAIT_US;
    uint64_t exitGraceUs_ = 0ULL;
    OnGameExit onGameExit_ = OnGameExit::Desktop;
    std::optional<AppRef> launcherApp_;

    AppPresences apps_{};
    uint32_t appsRevision_ = 0U;
    AppFlags closing_{};
    AppCloseStates closeState_{};
    std::array<uint64_t, MAX_APPS> closeDeadlinesUs_{};
    std::optional<AppRef> currentApp_;
    bool appStarting_ = false;
    uint64_t startDeadlineUs_ = 0ULL;
    bool exitGracePending_ = false;
    uint64_t exitGraceDeadlineUs_ = 0ULL;
};

} // namespace satellite::screen
