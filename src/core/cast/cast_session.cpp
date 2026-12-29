// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/cast_session.h"

#include <algorithm>
#include <utility>

namespace satellite::cast {

using screen::EndReason;

namespace {

constexpr TimeMs CONNECT_LIMIT = 10 * SECOND; // for the link and the proof together
constexpr TimeMs LAUNCH_LIMIT = 30 * SECOND;
constexpr TimeMs PERSON_LIMIT = 60 * SECOND; // when somebody at the TV is asked
constexpr TimeMs JOIN_LIMIT = 10 * SECOND;
constexpr TimeMs START_LIMIT = 15 * SECOND; // the receiver gives up after 12 s, and says so
constexpr TimeMs OTHER_LIMIT = 13 * SECOND; // which holds for another sender's start as well
constexpr TimeMs FAILURE_SHOWN = 30 * SECOND;
constexpr TimeMs STOP_LIMIT = 2 * SECOND;
constexpr TimeMs LATE_APP_LIMIT = 10 * SECOND; // for one still coming up when it is not wanted

constexpr TimeMs STATUS_EVERY = SECOND;
constexpr TimeMs FIGURES_EVERY = 5 * SECOND;
// Chrome's own: a silent device is asked after five seconds, and lost after ten.
constexpr TimeMs PING_AFTER = 5 * SECOND;
constexpr TimeMs SILENT_AFTER = 10 * SECOND;

struct TroubleText {
    CastTrouble trouble;
    const char* text;
};
constexpr TroubleText TROUBLES[] = {
    {CastTrouble::Unreachable, "it cannot be reached"},
    {CastTrouble::LinkLost, "its connection was lost"},
    {CastTrouble::NotProven, "it did not answer"},
    {CastTrouble::LaunchRefused, "somebody at the TV refused it"},
    {CastTrouble::LaunchFailed, "the receiver did not start"},
    {CastTrouble::ReceiverSilent, "the receiver does not answer"},
    {CastTrouble::ReceiverTooOld, "its receiver is too old for this version"},
    {CastTrouble::ReceiverClosed, "the receiver closed before it had a picture"},
    {CastTrouble::InUse, "another sender's picture is on it"},
    {CastTrouble::LeftAtTv, "somebody left the receiver at the TV"},
    {CastTrouble::StreamFailed, "the receiver lost the stream"},
};

// What a failure on the receiver ends the picture with, and whether this PC may start once
// more by itself: only where the way to the device failed, which may be better next time.
struct Verdict {
    StreamFault fault;
    EndReason reason;
    bool again;
};
constexpr Verdict VERDICTS[] = {
    {StreamFault::Unsupported, EndReason::ViewerFailed, false},
    {StreamFault::StartFailed, EndReason::ViewerFailed, false},
    {StreamFault::StartTimeout, EndReason::ViewerFailed, true},
    {StreamFault::ConnectionFailed, EndReason::ViewerLost, true},
    {StreamFault::StallTimeout, EndReason::ViewerLost, false},
    {StreamFault::DecoderFailed, EndReason::ViewerFailed, false},
    {StreamFault::SenderFailed, EndReason::ViewerFailed, false},
    {StreamFault::Unknown, EndReason::ViewerFailed, false},
};
Verdict verdictOn(StreamFault fault) {
    const auto* const found = std::find_if(std::begin(VERDICTS), std::end(VERDICTS),
                                           [&](const Verdict& one) { return one.fault == fault; });
    return found != std::end(VERDICTS) ? *found : VERDICTS[0];
}

StopReason effectiveStopReason(const StopAsked& asked) noexcept {
    if (asked.reason != StopReason::None) return asked.reason;
    return asked.failed ? StopReason::Failed : StopReason::None;
}

} // namespace

const char* troubleText(CastTrouble trouble) noexcept {
    const auto* const found =
        std::find_if(std::begin(TROUBLES), std::end(TROUBLES),
                     [&](const TroubleText& one) { return one.trouble == trouble; });
    return found != std::end(TROUBLES) ? found->text : "";
}

std::vector<CastEffect> CastSession::on(const CastEvent& event, TimeMs now) {
    now_ = now;
    std::visit([this](const auto& one) { take(one); }, event);
    return std::exchange(out_, {});
}

TimeMs CastSession::wakeAt() const { return std::min({limit_, askAt_, pingAt_, silentAt_}); }

CastStanding CastSession::standing() const {
    if (!playing()) return CastStanding::Off;
    if (phase_ == Phase::Reconnecting) return CastStanding::Stalled;
    if (phase_ != Phase::Live) return CastStanding::Starting;
    return stalled_ ? CastStanding::Stalled : CastStanding::Showing;
}

// ---- What was asked for -------------------------------------------------------------

void CastSession::take(const PlayAsked& asked) {
    sound_ = asked.sound;
    hostSoundCapable_ = asked.hostSoundCapable;
    overlay_ = asked.overlay;
    captureStrategy_ = asked.captureStrategy;
    if (asked.app) launchApp_ = asked.app;
    viewerCount_ = asked.viewerCount;
    relaunched_ = false;
    restarted_ = false;
    reconnectAttempt_ = 0U;
    switch (phase_) {
    case Phase::Idle:
    case Phase::Reconnecting:
        enter(Phase::Connecting, CONNECT_LIMIT);
        out_.emplace_back(OpenLink{});
        return;
    case Phase::Connecting:
    case Phase::Proving:
    case Phase::Launching:
    case Phase::Joining:
        return; // on its way
    case Phase::Starting:
    case Phase::Live:
    case Phase::Lingering:
        start();
        return;
    case Phase::Stopping:
        playNext_ = true;
        return;
    }
}

void CastSession::take(const SoundAsked& asked) {
    sound_ = asked.sound;
    if (!hasStream()) return;
    // Glitch-free TV audio toggle: when m=audio was already negotiated
    // (hostSoundCapable_ or initial sound_), toggle RTP emission in place
    // without restarting the WebRTC PeerConnection.
    if (sound_ && !streamHasAudioTrack_) {
        start();
    } else if (!stream_.empty()) {
        out_.emplace_back(SetStreamSound{sound_});
    }
}

void CastSession::take(const OverlayAsked& asked) {
    overlay_ = asked.overlay;
    if (!hasStream() || !app_ || !app_->speaks) return;
    sayToApp(DISH_NAMESPACE, overlayRequest(++requests_, overlay_));
}

void CastSession::take(const AppPrepareAsked& asked) {
    launchApp_ = asked.app;
    if (!app_ || !app_->speaks) return;
    sayToApp(DISH_NAMESPACE, appPrepareRequest(++requests_, asked.app));
}

void CastSession::take(const NoticeAsked& asked) {
    if (asked.viewerCount) viewerCount_ = asked.viewerCount;
    if (!hasStream() || !app_ || !app_->speaks) return;
    sayToApp(DISH_NAMESPACE, streamNoticeRequest(asked.kind, asked.label, asked.viewerCount));
}

void CastSession::take(const StopAsked& asked) {
    playNext_ = false;
    const StopReason reason = effectiveStopReason(asked);
    const bool failed = reason == StopReason::Failed;
    switch (phase_) {
    case Phase::Idle:
    case Phase::Stopping:
        return;
    case Phase::Connecting:
    case Phase::Proving:
        hangUp();
        return;
    case Phase::Reconnecting:
        forget();
        return;
    case Phase::Launching:
        if (launched_) {
            enter(Phase::Stopping, LATE_APP_LIMIT);
        } else {
            hangUp();
        }
        return;
    case Phase::Joining:
        stopApp(failed ? StopReason::None : reason);
        return;
    case Phase::Starting:
    case Phase::Live:
        if (failed && hasStream()) {
            dropStream();
            sayToApp(DISH_NAMESPACE, stopNotice(StopReason::Failed));
            linger();
        } else {
            stopApp(reason);
        }
        return;
    case Phase::Lingering:
        if (!failed) stopApp(reason);
        return;
    }
}

// ---- The link -----------------------------------------------------------------------

void CastSession::take(const LinkUp&) {
    if (phase_ != Phase::Connecting) return;
    phase_ = Phase::Proving; // within the same limit, and no other
    out_.emplace_back(ChallengeDevice{});
}

void CastSession::take(const LinkDown&) {
    loseLink(phase_ == Phase::Connecting ? CastTrouble::Unreachable : CastTrouble::LinkLost);
}

void CastSession::take(const ProofJudged& judged) {
    if (phase_ != Phase::Proving) return;
    if (judged.fault != AuthFault::None) {
        end(EndReason::ViewerFailed, CastTrouble::NotProven, authFaultText(judged.fault));
        hangUp();
        return;
    }
    connected_ = true;
    noteAlive();
    sayToTv(CONNECTION_NAMESPACE, std::string(CONNECT));
    lookForApp();
}

void CastSession::take(const Heard& heard) {
    if (!linked()) return;
    const CastMessage& message = heard.message;
    if (phase_ != Phase::Proving) noteAlive();
    if (message.nameSpace == HEARTBEAT_NAMESPACE) {
        if (message.text() != nullptr && isOfType(*message.text(), "PING")) sayAlive(PONG);
        return;
    }
    if (phase_ == Phase::Proving) {
        const bool isAnswer = message.nameSpace == AUTH_NAMESPACE && message.source == PLATFORM;
        if (isAnswer && message.binary() != nullptr) {
            out_.emplace_back(JudgeProof{*message.binary()});
        }
        return;
    }
    if (message.text() == nullptr) return;
    if (message.source == PLATFORM) {
        hearPlatform(message);
    } else if (app_ && message.source == app_->transportId) {
        hearApp(message);
    }
}

void CastSession::noteAlive() {
    pingAt_ = now_ + PING_AFTER;
    silentAt_ = now_ + SILENT_AFTER;
}

void CastSession::take(const TimePassed&) {
    if (now_ >= silentAt_) {
        loseLink(CastTrouble::LinkLost);
        return;
    }
    if (now_ >= pingAt_) {
        pingAt_ = now_ + PING_AFTER;
        sayAlive(PING);
    }
    if (now_ >= limit_) {
        runOut();
        return;
    }
    if (now_ < askAt_) return;
    if (phase_ == Phase::Joining) {
        askStatus();
    } else {
        askAt_ = now_ + FIGURES_EVERY;
        sayToApp(DISH_NAMESPACE, figuresRequest(++requests_));
    }
}

void CastSession::runOut() {
    switch (phase_) {
    case Phase::Idle:
    case Phase::Live:
        return;
    case Phase::Connecting:
        loseLink(CastTrouble::Unreachable);
        return;
    case Phase::Reconnecting:
        enter(Phase::Connecting, CONNECT_LIMIT);
        out_.emplace_back(OpenLink{});
        return;
    case Phase::Proving:
        end(EndReason::ViewerFailed, CastTrouble::NotProven);
        hangUp();
        return;
    case Phase::Launching:
        end(EndReason::ViewerFailed, CastTrouble::LaunchFailed);
        if (launched_) {
            enter(Phase::Stopping, LATE_APP_LIMIT);
        } else {
            hangUp();
        }
        return;
    case Phase::Joining:
        end(EndReason::ViewerFailed, CastTrouble::ReceiverSilent);
        stopApp();
        return;
    case Phase::Starting:
        end(EndReason::ViewerFailed, other_ ? CastTrouble::InUse : CastTrouble::ReceiverSilent);
        stopApp();
        return;
    case Phase::Lingering:
        stopApp();
        return;
    case Phase::Stopping:
        hangUp();
        return;
    }
}

// ---- The platform -------------------------------------------------------------------

void CastSession::hearPlatform(const CastMessage& message) {
    if (message.nameSpace == CONNECTION_NAMESPACE) {
        if (isOfType(*message.text(), "CLOSE")) {
            connected_ = false;
            app_.reset();
            loseLink(CastTrouble::LinkLost);
        }
        return;
    }
    if (message.nameSpace != PLATFORM_NAMESPACE) return;
    std::visit([this](const auto& said) { hear(said); }, readPlatformSaid(*message.text()));
}

void CastSession::hear(const std::monostate&) {}

void CastSession::hear(const PlatformStatus& status) {
    const bool sameApp = app_ && status.app && status.app->sessionId == app_->sessionId;
    switch (phase_) {
    case Phase::Idle:
    case Phase::Connecting:
    case Phase::Proving:
    case Phase::Reconnecting:
        return;
    case Phase::Launching:
        if (status.app && status.app->sessionId != closedSession_) {
            join(*status.app);
        } else if (!status.app && !launched_) {
            launched_ = true;
            sayToTv(PLATFORM_NAMESPACE, launchRequest(++requests_));
        }
        return;
    case Phase::Joining:
    case Phase::Starting:
    case Phase::Live:
    case Phase::Lingering:
        if (!sameApp) {
            loseApp(status.taken);
        } else if (!app_->speaks && status.app->speaks) {
            app_->speaks = true;
            askStatus();
        }
        return;
    case Phase::Stopping:
        if (app_ && !sameApp) {
            app_.reset();
            hangUp();
        } else if (!app_ && status.app) { // it came up after all
            app_ = RunningApp{status.app->sessionId, status.app->transportId, false};
            stopApp();
        }
        return;
    }
}

void CastSession::hear(const LaunchWaits&) {
    if (phase_ == Phase::Launching) limit_ = now_ + PERSON_LIMIT;
}

void CastSession::hear(const LaunchFailed& failed) {
    if (phase_ == Phase::Launching) {
        if (failed.refused) {
            end(EndReason::Stopped, CastTrouble::LaunchRefused);
        } else {
            end(EndReason::ViewerFailed, CastTrouble::LaunchFailed);
        }
        hangUp();
    } else if (phase_ == Phase::Stopping && !app_) {
        hangUp();
    }
}

void CastSession::hear(const RequestRefused&) {
    if (phase_ == Phase::Launching) {
        hear(LaunchFailed{});
    } else if (phase_ == Phase::Stopping) { // there is nothing left to stop
        app_.reset();
        hangUp();
    }
}

// ---- The receiver -------------------------------------------------------------------

void CastSession::hearApp(const CastMessage& message) {
    if (message.nameSpace == CONNECTION_NAMESPACE) {
        if (isOfType(*message.text(), "CLOSE")) loseApp(false);
        return;
    }
    if (message.nameSpace != DISH_NAMESPACE) return;
    const auto said = readReceiverSaid(*message.text());
    if (!said) return;
    // An offer or an error is for one request, and only while that is under way.
    const bool toStart = startRequest_ != 0 && said->requestId == startRequest_;
    if (std::holds_alternative<StreamOffer>(said->what) && !toStart) return;
    if (const auto* const fault = std::get_if<ReceiverFault>(&said->what)) {
        const bool toAnswer = answerRequest_ != 0 && said->requestId == answerRequest_;
        if (toStart) hear(*fault);
        if (toAnswer) failRequest(*fault);
        return;
    }
    std::visit([this](const auto& what) { hear(what); }, said->what);
}

void CastSession::hear(const ReceiverStatus& status) {
    display_ = status.display;
    if (phase_ == Phase::Joining) {
        if (status.protocol < LEAST_PROTOCOL) {
            end(EndReason::ViewerFailed, CastTrouble::ReceiverTooOld);
            stopApp();
            return;
        }
        // Whatever it shows now is not this PC's.
        pastFailure_ = status.failure ? status.failure->stream : "";
        noteOther(status);
        start();
    } else if (phase_ == Phase::Lingering) {
        noteOther(status);
    } else if (phase_ == Phase::Starting && !hasStream()) {
        waitForOther(status);
    } else if (phase_ == Phase::Starting || phase_ == Phase::Live) {
        followStream(status);
    }
}

void CastSession::followStream(const ReceiverStatus& status) {
    if (status.failure && status.failure->stream != pastFailure_) {
        failStream(status.failure->fault);
        return;
    }
    if (stream_.empty()) return; // the offer that names it is on its way
    if (!status.stream || status.stream->name != stream_) {
        end(EndReason::ViewerLost, CastTrouble::StreamFailed);
        noteOther(status); // one that took its place is not this PC's to stop
        stopApp();
        return;
    }
    stalled_ = status.stream->stage == StreamStage::Stalled;
    if (phase_ == Phase::Starting && status.stream->stage != StreamStage::Starting) {
        phase_ = Phase::Live;
        reconnectAttempt_ = 0U;
        limit_ = NEVER;
        askAt_ = now_ + FIGURES_EVERY;
    }
}

// Another sender was first. One that shows no picture loses the TV within its 12 s.
void CastSession::waitForOther(const ReceiverStatus& status) {
    if (status.failure) pastFailure_ = status.failure->stream;
    noteOther(status);
    if (!other_) {
        start();
        return;
    }
    if (*other_ == StreamStage::Starting) return;
    end(EndReason::ViewerFailed, CastTrouble::InUse);
    hangUp();
}

void CastSession::noteOther(const ReceiverStatus& status) {
    other_.reset();
    if (status.stream) other_ = status.stream->stage;
}

void CastSession::hear(const StreamOffer& offer) {
    startRequest_ = 0;
    other_.reset();
    stream_ = offer.stream;
    out_.emplace_back(TakeOffer{offer, sound_, streamHasAudioTrack_});
}

void CastSession::hear(const StreamCandidate& candidate) {
    if (isStream(candidate.stream)) out_.emplace_back(TakeCandidate{candidate});
}

void CastSession::hear(const StreamFigures& figures) { figures_ = figures; }

void CastSession::hear(const ReceiverLeave& leave) {
    if (!playing()) return;
    if (!leave.stream.empty() && !stream_.empty() && leave.stream != stream_) return;
    dropStream();
    end(EndReason::Stopped, CastTrouble::LeftAtTv);
    hangUp();
}

// To the start under way.
void CastSession::hear(const ReceiverFault& fault) {
    startRequest_ = 0;
    if (fault == ReceiverFault::NotOwner) {
        const bool shows = other_ && *other_ != StreamStage::Starting;
        if (shows) {
            end(EndReason::ViewerFailed, CastTrouble::InUse);
            hangUp();
        } else {
            other_ = StreamStage::Starting;
            enter(Phase::Starting, OTHER_LIMIT);
        }
        return;
    }
    end(EndReason::ViewerFailed, CastTrouble::StreamFailed, receiverFaultText(fault));
    // These two are on the TV, for whoever is there to read them.
    if (fault == ReceiverFault::Unsupported || fault == ReceiverFault::StartFailed) {
        linger();
    } else {
        stopApp();
    }
}

// To the answer under way. That the stream is not on is said better by the status.
void CastSession::failRequest(ReceiverFault fault) {
    answerRequest_ = 0;
    if (fault == ReceiverFault::InactiveSession) return;
    end(EndReason::ViewerFailed, CastTrouble::StreamFailed, receiverFaultText(fault));
    dropStream();
    sayToApp(DISH_NAMESPACE, stopNotice(true));
    linger();
}

// ---- The stream ---------------------------------------------------------------------

void CastSession::take(const StreamAnswered& answered) {
    if (!isStream(answered.stream)) return;
    answerRequest_ = ++requests_;
    sayToApp(DISH_NAMESPACE, answerRequest(answerRequest_, stream_, answered.sdp));
}

void CastSession::take(const CandidateFound& found) {
    if (isStream(found.stream)) {
        sayToApp(DISH_NAMESPACE, candidateNotice(stream_, found.candidate));
    }
}

void CastSession::take(const StreamBroken& broken) {
    if (!isStream(broken.stream)) return;
    failStream(StreamFault::ConnectionFailed);
    // The receiver may not have noticed.
    if (phase_ == Phase::Lingering) sayToApp(DISH_NAMESPACE, stopNotice(true));
}

void CastSession::failStream(StreamFault fault) {
    const Verdict verdict = verdictOn(fault);
    if (verdict.again && !restarted_) {
        restarted_ = true;
        start();
        return;
    }
    dropStream();
    end(verdict.reason, CastTrouble::StreamFailed, streamFaultText(fault));
    linger();
}

void CastSession::start() {
    dropStream();
    enter(Phase::Starting, START_LIMIT);
    streamSound_ = sound_;
    streamHasAudioTrack_ = sound_ || hostSoundCapable_;
    startRequest_ = ++requests_;
    if (launchApp_ && !launchApp_->title.empty() && app_ && app_->speaks) {
        sayToApp(DISH_NAMESPACE, appPrepareRequest(++requests_, *launchApp_));
    }
    sayToApp(DISH_NAMESPACE, startRequest(startRequest_, streamHasAudioTrack_, overlay_,
                                          captureStrategy_, launchApp_, viewerCount_));
}

void CastSession::dropStream() {
    startRequest_ = 0;
    answerRequest_ = 0;
    figures_ = {};
    if (stream_.empty()) return;
    pastFailure_ = std::exchange(stream_, {});
    out_.emplace_back(DropStream{});
}

// ---- The receiver's coming and going ------------------------------------------------

void CastSession::lookForApp() {
    enter(Phase::Launching, LAUNCH_LIMIT);
    launched_ = false;
    sayToTv(PLATFORM_NAMESPACE, platformStatusRequest(++requests_));
}

void CastSession::join(const RunningApp& app) {
    enter(Phase::Joining, JOIN_LIMIT);
    app_ = app;
    other_.reset(); // as far as is known
    sayToApp(CONNECTION_NAMESPACE, std::string(CONNECT));
    if (app.speaks) askStatus();
}

void CastSession::askStatus() {
    askAt_ = now_ + STATUS_EVERY;
    sayToApp(DISH_NAMESPACE, statusRequest(++requests_));
}

// `taken`: somebody started another app. Otherwise a receiver that goes before it had
// anything to show has closed by itself, as it does thirty seconds after a failure.
void CastSession::loseApp(bool taken) {
    const bool hadPicture = !stream_.empty();
    dropStream();
    closedSession_ = app_ ? app_->sessionId : "";
    app_.reset();
    const bool tooSoon = phase_ == Phase::Joining || (phase_ == Phase::Starting && !hadPicture);
    if (tooSoon && !taken) {
        if (!relaunched_) {
            relaunched_ = true;
            lookForApp();
            return;
        }
        end(EndReason::ViewerFailed, CastTrouble::ReceiverClosed);
    } else if (playing()) {
        end(EndReason::Stopped, CastTrouble::LeftAtTv);
    }
    hangUp();
}

void CastSession::linger() { enter(Phase::Lingering, FAILURE_SHOWN); }

void CastSession::stopApp(StopReason reason) {
    dropStream();
    if (!app_ || other_) { // nothing to stop, or another sender's picture is on it
        hangUp();
        return;
    }
    const std::string stop = stopAppRequest(++requests_, app_->sessionId);
    if (app_->speaks) sayToApp(DISH_NAMESPACE, stopNotice(reason));
    sayToTv(PLATFORM_NAMESPACE, stop);
    enter(Phase::Stopping, STOP_LIMIT);
}

void CastSession::loseLink(CastTrouble trouble) {
    const bool open = phase_ != Phase::Idle && phase_ != Phase::Reconnecting;
    const bool eligibleReconnect = maxReconnectRetries_ > 0U &&
                                   reconnectAttempt_ < maxReconnectRetries_ &&
                                   (phase_ == Phase::Live || (reconnectAttempt_ > 0U && playing()));
    dropStream();
    if (eligibleReconnect) {
        if (open) out_.emplace_back(CloseLink{});
        const uint8_t attempt = reconnectAttempt_++;
        const auto backoffMs = static_cast<TimeMs>(uint64_t{SECOND} << attempt); // 1s, 2s, 4s
        pingAt_ = NEVER;
        silentAt_ = NEVER;
        connected_ = false;
        app_.reset();
        closedSession_.clear();
        enter(Phase::Reconnecting, backoffMs);
        return;
    }
    if (playing()) end(EndReason::ViewerLost, trouble);
    if (open) out_.emplace_back(CloseLink{});
    forget();
}

// On purpose, and said so: a TV that is only cut off shows that the connection was lost.
void CastSession::hangUp() {
    sayToApp(CONNECTION_NAMESPACE, std::string(CLOSE));
    if (connected_) sayToTv(CONNECTION_NAMESPACE, std::string(CLOSE));
    out_.emplace_back(CloseLink{});
    forget();
}

void CastSession::forget() {
    enter(Phase::Idle, NEVER);
    pingAt_ = NEVER;
    silentAt_ = NEVER;
    connected_ = false;
    reconnectAttempt_ = 0U;
    app_.reset();
    closedSession_.clear();
    display_.reset();
    if (std::exchange(playNext_, false)) {
        take(PlayAsked{sound_, overlay_, captureStrategy_, hostSoundCapable_, launchApp_,
                       viewerCount_});
    }
}

// -------------------------------------------------------------------------------------

void CastSession::enter(Phase phase, TimeMs forMs) {
    phase_ = phase;
    limit_ = forMs == NEVER ? NEVER : now_ + forMs;
    askAt_ = NEVER;
}

void CastSession::end(EndReason reason, CastTrouble trouble, const char* why) {
    out_.emplace_back(ReportEnd{reason, trouble, why != nullptr ? why : troubleText(trouble)});
}

void CastSession::sayToTv(std::string_view nameSpace, std::string text) {
    out_.emplace_back(
        Say{{sender_, std::string(PLATFORM), std::string(nameSpace), std::move(text)}});
}

void CastSession::sayToApp(std::string_view nameSpace, std::string text) {
    if (!app_) return;
    out_.emplace_back(Say{{sender_, app_->transportId, std::string(nameSpace), std::move(text)}});
}

void CastSession::sayAlive(std::string_view text) {
    out_.emplace_back(Say{{std::string(FIRST_SENDER), std::string(PLATFORM),
                           std::string(HEARTBEAT_NAMESPACE), std::string(text)}});
}

} // namespace satellite::cast
