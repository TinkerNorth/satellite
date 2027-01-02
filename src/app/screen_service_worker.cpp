// SPDX-License-Identifier: LGPL-3.0-or-later
// ScreenService single-snapshot worker loop (SAT-11):
//   * takeRoundInputs() captures every inbound atomic flag, queue, and question
//     under one `screen.state` lock at the top of each round.
//   * runRound(RoundInputs) drives the round solely from that coherent snapshot
//     and the ScreenDomain plan; nothing below it re-reads inbound atomic flags.
#include "app/screen_service.h"

#include "core/session_service.h"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <utility>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {

constexpr auto LOOK_EVERY = 250ms;

struct ActiveRoundSlot {
    const ScreenService* service = nullptr;
    ScreenService::RoundInputs* inputs = nullptr;
};

thread_local ActiveRoundSlot t_activeRound{};

class ActiveRoundGuard {
  public:
    ActiveRoundGuard(const ScreenService* service, ScreenService::RoundInputs* inputs) noexcept
        : prev_(t_activeRound) {
        t_activeRound = {service, inputs};
    }
    ~ActiveRoundGuard() noexcept { t_activeRound = prev_; }
    ActiveRoundGuard(const ActiveRoundGuard&) = delete;
    ActiveRoundGuard& operator=(const ActiveRoundGuard&) = delete;

  private:
    ActiveRoundSlot prev_;
};

} // namespace

ScreenService::RoundInputs* ScreenService::activeRound() const noexcept {
    return t_activeRound.service == this ? t_activeRound.inputs : nullptr;
}

bool ScreenService::isStopping() const noexcept {
    if (const RoundInputs* r = activeRound()) {
        return r->stopping || stopping_.load(std::memory_order_seq_cst);
    }
    return stopping_.load(std::memory_order_seq_cst);
}

bool ScreenService::takeRestoreDisplaysRequested() noexcept {
    if (RoundInputs* r = activeRound()) {
        return std::exchange(r->restoreDisplaysRequested, false);
    }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return blanking_.takeRestoreRequestedLocked();
}

bool ScreenService::isRestoreDisplaysRequested() const noexcept {
    if (const RoundInputs* r = activeRound()) { return r->restoreDisplaysRequested; }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return blanking_.isRestoreRequestedLocked();
}

void ScreenService::applyCastEnding(const CastEnding& ending) {
    bool isThere = false;
    change([&](ScreenDomain& dom) -> DomainEffects {
        isThere = ending.play == castPlay_;
        if (!isThere) { return {}; }
        castOverlay_ = cast::StreamOverlayMode::Off;
        castFailure_ = {castKnown_[ending.device].name, ending.reason, ending.trouble, ending.why};
        castFailedAt_ = Clock::now();
        return dom.onCastFailed(ending.device, ending.reason);
    });
    if (!isThere) { return; }
    const bool isProof = ending.trouble == cast::CastTrouble::NotProven;
    note(ending.reason == EndReason::Stopped ? LogLevel::INFO : LogLevel::WARN,
         (isProof ? "The Cast device did not prove that it is one: "
                  : "The picture on the Cast device ended: ") +
             ending.why);
}

void ScreenService::runJobs(std::vector<Job>& jobs) {
    auto& castSup = castSupervisor_.get();
    while (!jobs.empty()) {
        std::vector<Job> batch;
        batch.swap(jobs);
        for (const Job& job : batch) {
            if (job.kind == Job::Kind::SetCastOverlay) {
                onPort([&] { ports_.cast.setOverlay(job.cast, job.overlay); });
            } else if (job.kind == Job::Kind::PrepareCastApp && job.hasLaunchAppEntry) {
                const cast::LaunchAppInfo info =
                    castSup.buildLaunchAppInfo(*this, job.launchAppEntry);
                onPort([&] { ports_.cast.prepareApp(job.cast, info); });
            } else if (job.kind == Job::Kind::SendCastNotice) {
                onPort([&] {
                    ports_.cast.sendNotice(job.cast, job.noticeKind, job.noticeText,
                                           job.noticeDurationMs, job.viewerCount);
                });
            } else if (job.kind == Job::Kind::StartApp) {
                const std::optional<int64_t> failed =
                    onPort([&] { return ports_.apps.start(job.appId); });
                if (failed) {
                    note(LogLevel::WARN,
                         "An app could not be started (" + std::to_string(*failed) + ")");
                    if (job.app != DESKTOP_APP) {
                        change([&](ScreenDomain& dom) { return dom.onAppStartFailed(job.app); });
                    }
                }
            } else if (job.kind == Job::Kind::BringAppForward) {
                onPort([&] { ports_.apps.bringForward(job.appId); });
            } else if (job.kind == Job::Kind::AskAppToClose) {
                const AppCloseAttempt attempt =
                    onPort([&] { return ports_.apps.askToClose(job.appId, job.force); });
                if (attempt == AppCloseAttempt::Refused) {
                    change([&](ScreenDomain& dom) { return dom.onAppCloseRefused(job.app); });
                } else if (attempt == AppCloseAttempt::AlreadyStopped) {
                    refreshApps();
                }
            } else if (job.kind == Job::Kind::CancelAppStart) {
                onPort([&] { ports_.apps.cancelStart(job.appId, job.force); });
            } else if (job.kind == Job::Kind::StartCast) {
                std::optional<cast::LaunchAppInfo> launchInfo;
                if (job.hasLaunchAppEntry) {
                    launchInfo = castSup.buildLaunchAppInfo(*this, job.launchAppEntry);
                }
                const bool hostSoundOk =
                    soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
                onPort([&] {
                    ports_.cast.startWith(job.cast, job.castPlay, job.sound, job.overlay,
                                          job.captureStrategy, hostSoundOk, launchInfo,
                                          job.viewerCount);
                });
            } else if (job.kind == Job::Kind::SetCastSound) {
                onPort([&] { ports_.cast.setSound(job.cast, job.sound); });
            } else if (job.kind == Job::Kind::StopCast) {
                if (castSup.activeCast() && castSup.activeCast()->device == job.cast) {
                    castSup.dropActiveMedia(*this, true);
                }
                onPort([&] { ports_.cast.stop(job.cast, job.reason); });
            }
        }
    }
}

ScreenService::RoundInputs ScreenService::takeRoundInputs() {
    RoundInputs in;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    in.stopping = stopping_.load(std::memory_order_seq_cst);
    in.supportChanged = supportChanged_.exchange(false, std::memory_order_seq_cst);
    in.configChanged = configChanged_.exchange(false, std::memory_order_seq_cst);
    in.appsChanged = appsChanged_.exchange(false, std::memory_order_seq_cst);
    in.castChanged = castChanged_.exchange(false, std::memory_order_seq_cst);
    in.castDiscoveryAsked = std::exchange(castAsked_, false);
    in.restoreDisplaysRequested = blanking_.takeRestoreRequestedLocked();
    if (const uint8_t reqMode = clientSessionModeRequested_.exchange(0U, std::memory_order_acq_rel);
        reqMode != 0U) {
        in.requestedSessionMode =
            reqMode == 2U ? SessionModeKind::Game
                          : (reqMode == 3U ? SessionModeKind::Desktop : SessionModeKind::Auto);
    }
    in.externalEpochMoved = external_.takeEpochMoved();
    in.externalStopRequested = external_.takeStopRequested();
    if (in.externalStopRequested) { in.externalStopCallback = external_.stopCallbackLocked(); }
    jobs_.swap(in.jobs);
    castEndings_.swap(in.castEndings);
    in.pendingCastStop = std::exchange(pendingCastStop_, std::nullopt);
    pendingVirtualAcquires_.swap(in.pendingVirtualAcquires);
    pendingVirtualLeaseReleases_.swap(in.pendingVirtualLeaseReleases);
    in.asked = asked_;
    return in;
}

bool ScreenService::runRoundForTest(RoundInputs inputs) {
    if (worker_.joinable()) { std::abort(); }
    const ScopedThreadRole role(ThreadRole::ScreenWorker);
    return runRound(std::move(inputs));
}

bool ScreenService::runRound(RoundInputs inputs) {
    const ActiveRoundGuard roundGuard(this, &inputs);
    if (inputs.supportChanged || inputs.configChanged) { refreshSupport(); }
    if (inputs.appsChanged) { refreshApps(); }
    tickBlankConfirm();
    pictureSupervisor_.get().convergeRestoreDisplays(*this);
    if (inputs.requestedSessionMode) {
        const SessionModeKind nextMode = *inputs.requestedSessionMode;
        change([this, nextMode](ScreenDomain&) -> DomainEffects {
            if (sessionModeOverride_ != nextMode) {
                sessionModeOverride_ = nextMode;
                epoch_.move();
            }
            return {};
        });
    }
    if (inputs.externalEpochMoved) { sessions_.notifyScreenEpochMoved(); }
    if (inputs.externalStopRequested) {
        if (inputs.externalStopCallback) {
            inputs.externalStopCallback();
        } else {
            stopExternalMedia();
        }
    }
    for (const CastEnding& ending : inputs.castEndings) { applyCastEnding(ending); }
    change([this](ScreenDomain& dom) { return dom.onTick(nowUs()); });
    runJobs(inputs.jobs);
    castSupervisor_.get().convergeMedia(*this);
    pictureSupervisor_.get().convergeVirtualAcquires(*this);
    pictureSupervisor_.get().convergePicture(*this);
    pictureSupervisor_.get().convergeVirtualReleases(*this);
    audioSupervisor_.get().converge(*this);
    pictureSupervisor_.get().convergeKeepAwake(*this);
    castSupervisor_.get().convergeDiscovery(*this);
    watch();
    collectClosed();
    laneCoord_.tellDestinations(mutex_, [this](const std::function<void()>& fn) { onPort(fn); });
    convergeLanes();
    answerConsent(inputs.asked.consent);
    answerCheck(inputs.asked.check);
    if (inputs.stopping && !laneCoord_.lanes().running()) {
        pictureSupervisor_.get().detachMultiPictures(*this);
        encodePool_.get().shutdownAll();
        pictureSupervisor_.get().convergeVirtualReleases(*this);
        audioSupervisor_.get().detach(*this);
        return false;
    }
    // Requeue any follow-up effects generated by late-round worker transitions
    // (watch/collectClosed/convergeLanes) so the next round executes them cleanly.
    bool requeued = false;
    if (!inputs.jobs.empty() || !inputs.pendingVirtualAcquires.empty() ||
        !inputs.pendingVirtualLeaseReleases.empty() || inputs.restoreDisplaysRequested ||
        inputs.pendingCastStop.has_value()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!inputs.jobs.empty()) {
            jobs_.insert(jobs_.begin(), std::make_move_iterator(inputs.jobs.begin()),
                         std::make_move_iterator(inputs.jobs.end()));
        }
        if (!inputs.pendingVirtualAcquires.empty()) {
            pendingVirtualAcquires_.insert(
                pendingVirtualAcquires_.begin(),
                std::make_move_iterator(inputs.pendingVirtualAcquires.begin()),
                std::make_move_iterator(inputs.pendingVirtualAcquires.end()));
        }
        if (!inputs.pendingVirtualLeaseReleases.empty()) {
            pendingVirtualLeaseReleases_.insert(pendingVirtualLeaseReleases_.begin(),
                                                inputs.pendingVirtualLeaseReleases.begin(),
                                                inputs.pendingVirtualLeaseReleases.end());
        }
        if (inputs.restoreDisplaysRequested) { blanking_.requestRestoreLocked(); }
        if (inputs.pendingCastStop && !pendingCastStop_) {
            pendingCastStop_ = inputs.pendingCastStop;
        }
        requeued = true;
    }
    if (requeued) { wake_->notify(); }
    return true;
}

void ScreenService::run() {
    while (runRound(takeRoundInputs())) { wake_->wait(nextLook()); }
}

std::optional<ScreenService::Clock::time_point> ScreenService::nextLook() {
    const auto now = Clock::now();
    std::optional<Clock::time_point> next = laneCoord_.nextWakeDeadline(now);
    const auto by = [&next](Clock::time_point at) { next = next ? std::min(*next, at) : at; };
    if (const auto dtlsDue = castSupervisor_.get().nextDtlsTimeout()) { by(*dtlsDue); }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (blanking_.pendingLocked()) {
        const int64_t remain = blanking_.remainingMsLocked(steadyNowMs());
        by(now + std::chrono::milliseconds(std::max<int64_t>(remain, 1)));
    }
    if (laneCoord_.lanes().liveCount() != 0U || laneCoord_.lanes().hasCast() ||
        !laneCoord_.credentialsLocked().empty() || external_.hasActiveLocked()) {
        by(now + LOOK_EVERY);
    }
    if (const std::optional<uint64_t> due = domain_.read().nextDueUs()) {
        by(startedAt_ + std::chrono::microseconds(*due));
    }
    return next;
}

} // namespace satellite::screen
