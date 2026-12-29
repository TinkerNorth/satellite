// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/app_session_state.h"

#include <algorithm>

namespace satellite::screen {

namespace {
constexpr uint64_t START_WAIT_US = 120'000'000ULL;
} // namespace

AppSessionState::AppSessionState(uint64_t closeWaitUs) noexcept : closeWaitUs_(closeWaitUs) {
    apps_[DESKTOP_APP] = {true, true};
}

void AppSessionState::makeCurrentApp(AppRef app, uint64_t nowUs, DomainEffects& effects) {
    const bool wasStarting = currentApp_ == app && appStarting_;
    const bool running = app < MAX_APPS && apps_[app].running;
    currentApp_ = app;
    appStarting_ = !running;
    if (running && app < MAX_APPS && closeState_[app] == AppCloseState::StillRunning) {
        closeState_[app] = AppCloseState::None;
    }
    if (app == DESKTOP_APP || (wasStarting && !running)) { return; }
    if (!running) { startDeadlineUs_ = nowUs + START_WAIT_US; }
    DomainEffect eff;
    eff.kind = running ? DomainEffectKind::BringAppForward : DomainEffectKind::StartApp;
    eff.app = app;
    effects.push_back(eff);
}

AppSessionState::CloseResultFlags AppSessionState::beginClose(AppRef app, uint64_t nowUs,
                                                              bool force, DomainEffects& effects) {
    CloseResultFlags res{};
    if (!force && closing_[app] && nowUs < closeDeadlinesUs_[app]) { return res; }
    if (apps_[app].running) {
        DomainEffect eff;
        eff.kind = DomainEffectKind::AskAppToClose;
        eff.app = app;
        eff.force = force;
        effects.push_back(eff);
        closing_[app] = true;
        closeState_[app] = AppCloseState::Closing;
        closeDeadlinesUs_[app] = nowUs + closeWaitUs_;
        res.changed = true;
    } else if (currentApp_ == app) {
        currentApp_.reset();
        appStarting_ = false;
        DomainEffect cancel;
        cancel.kind = DomainEffectKind::CancelAppStart;
        cancel.app = app;
        cancel.force = force;
        effects.push_back(cancel);
        res.changed = true;
        res.cancelledStartingApp = true;
    }
    return res;
}

void AppSessionState::handleAppExited(uint64_t nowUs, bool userClosed, DomainEffects& effects,
                                      const ExitEndStreamsFn& onExitEndStreams) {
    exitGracePending_ = false;
    exitGraceDeadlineUs_ = 0ULL;
    if (!userClosed && onGameExit_ == OnGameExit::Desktop) {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
        return;
    }
    if (!userClosed && onGameExit_ == OnGameExit::Launcher && launcherApp_ &&
        *launcherApp_ < MAX_APPS && *launcherApp_ != DESKTOP_APP &&
        apps_[*launcherApp_].installed && currentApp_ != *launcherApp_) {
        makeCurrentApp(*launcherApp_, nowUs, effects);
        return;
    }

    const std::optional<AppRef> exitedApp = currentApp_;
    const bool anyRemaining = onExitEndStreams ? onExitEndStreams(exitedApp) : false;
    if (!anyRemaining) {
        currentApp_.reset();
        appStarting_ = false;
    } else {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
    }
}

bool AppSessionState::onAppsUpdated(const AppPresences& apps, uint32_t revision,
                                    DomainEffects& effects,
                                    const ExitEndStreamsFn& onExitEndStreams) {
    const bool currentWasClosing =
        currentApp_ && *currentApp_ < MAX_APPS &&
        (closing_[*currentApp_] || closeState_[*currentApp_] != AppCloseState::None);
    const AppPresences beforeApps = apps_;
    const uint32_t beforeRev = appsRevision_;
    const std::optional<AppRef> beforeApp = currentApp_;
    const bool beforeStarting = appStarting_;
    const AppFlags beforeClosing = closing_;
    const AppCloseStates beforeCloseState = closeState_;

    apps_ = apps;
    appsRevision_ = revision;
    apps_[DESKTOP_APP] = {true, true};
    for (AppPresence& a : apps_) { a.running = a.running && a.installed; }
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (!apps_[i].running) {
            closing_[i] = false;
            closeState_[i] = AppCloseState::None;
        }
    }

    if (currentApp_) {
        const AppPresence& cur = apps_[*currentApp_];
        if (cur.running) {
            appStarting_ = false;
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0ULL;
        } else if (!appStarting_ || !cur.installed) {
            if (!currentWasClosing && cur.installed && exitGraceUs_ > 0ULL &&
                *currentApp_ != DESKTOP_APP) {
                exitGracePending_ = true;
            } else {
                handleAppExited(0ULL, currentWasClosing, effects, onExitEndStreams);
            }
        }
    } else {
        exitGracePending_ = false;
        exitGraceDeadlineUs_ = 0ULL;
    }

    return apps_ != beforeApps || appsRevision_ != beforeRev || currentApp_ != beforeApp ||
           appStarting_ != beforeStarting || closing_ != beforeClosing ||
           closeState_ != beforeCloseState || !effects.empty();
}

bool AppSessionState::onAppStartFailed(AppRef app) noexcept {
    if (currentApp_ != app || !appStarting_) { return false; }
    currentApp_.reset();
    appStarting_ = false;
    return true;
}

bool AppSessionState::onAppCloseRefused(AppRef app) noexcept {
    if (app >= MAX_APPS || app == DESKTOP_APP) { return false; }
    if (!apps_[app].running || closeState_[app] != AppCloseState::Closing) { return false; }
    closing_[app] = false;
    closeState_[app] = AppCloseState::StillRunning;
    return true;
}

bool AppSessionState::onTick(uint64_t nowUs, DomainEffects& effects,
                             const ExitEndStreamsFn& onExitEndStreams) {
    bool changed = false;
    if (appStarting_ && nowUs >= startDeadlineUs_) {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
        changed = true;
    }
    if (exitGracePending_) {
        if (!currentApp_ || apps_[*currentApp_].running) {
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0ULL;
        } else if (exitGraceDeadlineUs_ == 0ULL) {
            exitGraceDeadlineUs_ = nowUs + exitGraceUs_;
        } else if (nowUs >= exitGraceDeadlineUs_) {
            handleAppExited(nowUs, /*userClosed=*/false, effects, onExitEndStreams);
            changed = true;
        }
    }
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (closing_[i] && nowUs >= closeDeadlinesUs_[i]) {
            closing_[i] = false;
            closeState_[i] = apps_[i].running ? AppCloseState::StillRunning : AppCloseState::None;
            changed = true;
        }
    }
    return changed || !effects.empty();
}

std::optional<uint64_t> AppSessionState::nextDueUs() const noexcept {
    std::optional<uint64_t> due;
    const auto by = [&due](uint64_t atUs) { due = due ? std::min(*due, atUs) : atUs; };
    if (appStarting_) { by(startDeadlineUs_); }
    if (exitGracePending_) { by(exitGraceDeadlineUs_); }
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (closing_[i]) { by(closeDeadlinesUs_[i]); }
    }
    return due;
}

bool AppSessionState::namesApp(AppRef app) const noexcept {
    if (currentApp_ == app) { return true; }
    return app < MAX_APPS && (closing_[app] || closeState_[app] != AppCloseState::None);
}

} // namespace satellite::screen
