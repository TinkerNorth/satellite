// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/screen_director.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t START_WAIT_US = 120'000'000;
// So a client that starts a day later does not read last night's ending.
constexpr uint64_t ENDED_FOR_US = 600'000'000;

} // namespace

// ---- where things are ---------------------------------------------------------

ScreenDirector::Stream* ScreenDirector::streamOf(DeviceRef device) noexcept {
    for (Stream& stream : state_.streams) {
        if (stream.id != 0 && stream.device == device) return &stream;
    }
    return nullptr;
}

const ScreenDirector::Stream* ScreenDirector::streamOf(DeviceRef device) const noexcept {
    for (const Stream& stream : state_.streams) {
        if (stream.id != 0 && stream.device == device) return &stream;
    }
    return nullptr;
}

Place ScreenDirector::pictureAfter(DeviceRef caller, const ScreenPut& write) const noexcept {
    if (!write.video) return state_.picture;
    switch (*write.video) {
    case PictureTarget::None:
        break;
    case PictureTarget::Self:
        return {Place::Kind::Device, caller};
    case PictureTarget::Cast:
        return {Place::Kind::Cast, write.cast};
    }
    return {};
}

// ---- streams --------------------------------------------------------------------

// `write` leaves `stream`'s device viewing. Whether it is on this stream.
bool ScreenDirector::canKeep(const Stream* stream, const ScreenPut& write,
                             bool picture) const noexcept {
    if (stream == nullptr) return false;
    // Another viewer has another socket and cannot derive this stream's keys. One that
    // does not name the stream may have lost its packet numbers.
    if (write.viewer &&
        (stream->id != write.keep || write.viewer->port != stream->baseViewer.port ||
         write.viewer->salt != stream->baseViewer.salt)) {
        return false;
    }
    if (!picture || stream->params.video) return true;
    // A kept stream that gains the picture takes it from the viewer it was made for.
    const std::optional<VideoParams> gains = pickVideo(stream->viewer, host_);
    return gains && (!stream->shape || stream->shape == gains);
}

PutResult ScreenDirector::buildStream(const ViewerDescriptor& baseViewer,
                                      const QuickSettings& quickSettings, DeviceRef device,
                                      uint32_t id, bool picture, bool sound,
                                      Stream& out) const noexcept {
    if (baseViewer.port == 0) return PutResult::ViewerNeeded;
    const ViewerDescriptor effective =
        applyQuickSettings(baseViewer, quickSettings, isVirtualDisplayStrategy(host_.displayMode));
    out = {id, device, baseViewer, quickSettings, effective, {}, {}};
    out.params.cipher = pickCipher(effective, host_);
    out.params.reportEveryFrames = pickReportEveryFrames(effective.link);
    out.params.viewerPort = effective.port;
    if (picture) {
        out.params.video = pickVideo(effective, host_);
        if (!out.params.video) return PutResult::NothingPlayable;
        out.shape = out.params.video;
    }
    if (sound) out.params.audioChannels = soundChannels(effective);
    // A picture without the sound its viewer cannot play is still a picture.
    if (!picture && out.params.audioChannels == 0) return PutResult::NothingPlayable;
    return PutResult::Ok;
}

uint8_t ScreenDirector::soundChannels(const ViewerDescriptor& viewer) const noexcept {
    return soundPlays() ? pickAudioChannels(viewer) : uint8_t{0};
}

// Whether there is a sound and the place it would go to can play it.
bool ScreenDirector::playsSound(const Move& move, const Place& sound) const noexcept {
    if (!soundPlays()) return false;
    if (sound.kind != Place::Kind::Device) return true;
    if (move.replacement != nullptr && sound.ref == move.actor) {
        return soundChannels(move.replacement->viewer) != 0;
    }
    if (move.liveUpdate && sound.ref == move.actor) {
        return soundChannels(move.liveUpdate->viewer) != 0;
    }
    const Stream* stream = streamOf(sound.ref);
    return stream != nullptr && soundChannels(stream->viewer) != 0;
}

void ScreenDirector::endStream(Stream& stream, EndReason reason, ScreenEffects& out) noexcept {
    ScreenEffect effect;
    effect.kind = ScreenEffectKind::EndStream;
    effect.stream = stream.id;
    effect.device = stream.device;
    effect.reason = reason;
    out.add(effect);
    stream = {};
}

void ScreenDirector::adjustStream(Stream& stream, const Move& move, ScreenEffects& out) noexcept {
    const bool picture = move.picture.isDevice(stream.device);
    const uint8_t channels =
        move.sound.isDevice(stream.device) ? soundChannels(stream.viewer) : uint8_t{0};
    ScreenEffect effect;
    effect.stream = stream.id;
    effect.device = stream.device;
    if (picture != stream.params.video.has_value()) {
        if (!stream.shape) stream.shape = pickVideo(stream.viewer, host_);
        stream.params.video = picture ? stream.shape : std::nullopt;
        effect.kind = ScreenEffectKind::SetPicture;
        effect.params = stream.params;
        out.add(effect);
    }
    if (channels != stream.params.audioChannels) {
        stream.params.audioChannels = channels;
        effect.kind = ScreenEffectKind::SetSound;
        effect.sound = channels != 0;
        effect.params = stream.params;
        out.add(effect);
    }
}

void ScreenDirector::recordEnded(DeviceRef device, EndReason reason, EndedWhat what) noexcept {
    clearEnded(device);
    // The oldest goes first when every slot is taken: ended is newest first.
    std::move_backward(state_.ended.begin(), state_.ended.end() - 1, state_.ended.end());
    state_.ended.front() = {device, reason, what, state_.app, 0, 0};
}

void ScreenDirector::clearEnded(DeviceRef device) noexcept {
    const auto kept = std::remove_if(state_.ended.begin(), state_.ended.end(),
                                     [device](const Ended& e) { return e.device == device; });
    std::fill(kept, state_.ended.end(), Ended{});
}

// ---- moving the picture and the sound ---------------------------------------------

EndReason ScreenDirector::reasonFor(DeviceRef device, const Move& move) const noexcept {
    if (move.reason != EndReason::None) return move.reason;
    if (device == move.actor) return EndReason::Stopped;
    // For one that showed the picture it is the picture's: nobody has that when it was
    // stopped, whoever took the sound.
    const Place& now = state_.picture.isDevice(device) ? move.picture : move.sound;
    return now.kind != Place::Kind::None ? EndReason::TakenOver : EndReason::Stopped;
}

void ScreenDirector::moveCast(const Move& move, ScreenEffects& out) noexcept {
    const Place& from = state_.picture;
    const Place& to = move.picture;
    const bool soundBefore = state_.sound.kind == Place::Kind::Cast;
    const bool soundAfter = move.sound.kind == Place::Kind::Cast;
    ScreenEffect effect;
    if (from.kind == Place::Kind::Cast && from != to) {
        effect.kind = ScreenEffectKind::StopCast;
        effect.cast = from.ref;
        effect.reason = move.castReason != EndReason::None ? move.castReason : move.reason;
        if (effect.reason == EndReason::None) {
            effect.reason =
                to.kind == Place::Kind::None ? EndReason::Stopped : EndReason::TakenOver;
        }
        out.add(effect);
        // After its sound's, if it held one: of the two its picture's ending is the one
        // it reads.
        if (state_.castSender != move.actor) {
            recordEnded(state_.castSender, effect.reason, EndedWhat::Picture);
        }
        state_.castSender = 0;
    }
    if (to.kind != Place::Kind::Cast) return;
    effect = {};
    effect.cast = to.ref;
    effect.sound = soundAfter;
    if (from != to) {
        effect.kind = ScreenEffectKind::StartCast;
        out.add(effect);
        state_.castSender = move.actor;
    } else if (soundBefore != soundAfter) {
        effect.kind = ScreenEffectKind::SetCastSound;
        out.add(effect);
    }
}

void ScreenDirector::relocate(Move move, ScreenEffects& out) noexcept {
    const Place sound = soundPlace(move.route, move.picture);
    if (playsSound(move, sound)) move.sound = sound;
    const auto actorViews = [&] {
        return move.actor != 0 &&
               (streamOf(move.actor) != nullptr || state_.castSender == move.actor);
    };
    const bool viewed = actorViews();
    for (Stream& stream : state_.streams) {
        if (stream.id == 0) continue;
        if (!move.picture.isDevice(stream.device) && !move.sound.isDevice(stream.device)) {
            const EndReason reason = reasonFor(stream.device, move);
            // A device needs no telling what it just did.
            if (stream.device != move.actor) {
                recordEnded(stream.device, reason,
                            stream.params.video ? EndedWhat::Picture : EndedWhat::Sound);
            }
            endStream(stream, reason, out);
        }
    }
    moveCast(move, out);
    if (move.replacement != nullptr) {
        ScreenEffect effect;
        if (Stream* old = streamOf(move.actor)) {
            effect.replaces = old->id;
            endStream(*old, EndReason::Restarted, out);
        }
        // One slot is free: at most one other device holds a stream now.
        const auto slot = std::find_if(state_.streams.begin(), state_.streams.end(),
                                       [](const Stream& s) { return s.id == 0; });
        if (slot != state_.streams.end()) *slot = *move.replacement;
        effect.kind = ScreenEffectKind::MakeStream;
        effect.stream = move.replacement->id;
        effect.device = move.replacement->device;
        effect.params = move.replacement->params;
        effect.quickSettings = move.replacement->quickSettings;
        effect.viewerSalt = move.replacement->baseViewer.salt;
        out.add(effect);
    } else if (move.liveUpdate) {
        if (Stream* own = streamOf(move.actor)) {
            own->quickSettings = move.liveUpdate->quickSettings;
            own->viewer = move.liveUpdate->viewer;
            if (own->params.video && move.liveUpdate->video &&
                *move.liveUpdate->video != *own->params.video) {
                own->params.video = move.liveUpdate->video;
                own->shape = move.liveUpdate->video;
                ScreenEffect effect;
                effect.kind = ScreenEffectKind::UpdatePicture;
                effect.stream = own->id;
                effect.device = own->device;
                effect.params = own->params;
                effect.quickSettings = own->quickSettings;
                out.add(effect);
            }
        }
    }
    for (Stream& stream : state_.streams) {
        if (stream.id != 0) adjustStream(stream, move, out);
    }
    state_.picture = move.picture;
    state_.route = move.route;
    state_.sound = move.sound;
    // Also when it stops: one that hears the sound may still hold the ending of the
    // picture it had sent to a Cast device.
    if (viewed || actorViews()) clearEnded(move.actor);
}

void ScreenDirector::stopAll(EndReason reason, ScreenEffects& out, DeviceRef actor) noexcept {
    // Whoever held the sound has lost it too, and with no picture left the route is
    // the one a PC starts with.
    Move move;
    move.actor = actor;
    move.reason = reason;
    relocate(move, out);
}

void ScreenDirector::settle(const State& before) noexcept {
    const bool viewed =
        state_.picture.kind != Place::Kind::None || state_.sound.kind != Place::Kind::None;
    if (!viewed && state_.app == DESKTOP_APP) state_.app.reset();
    if (state_ == before) return;
    const uint32_t epoch = epoch_.move();
    for (Ended& ended : state_.ended) {
        if (ended.device != 0 && ended.epoch == 0) ended.epoch = epoch;
    }
}

// ---- events -------------------------------------------------------------------------

void ScreenDirector::makeCurrent(AppRef app, uint64_t nowUs, ScreenEffects& out) noexcept {
    const bool wasStarting = state_.app == app && state_.starting;
    const bool running = state_.apps[app].running;
    state_.app = app;
    state_.starting = !running;
    if (running && state_.closeState[app] == AppCloseState::StillRunning) {
        state_.closeState[app] = AppCloseState::None;
    }
    if (app == DESKTOP_APP || (wasStarting && !running)) return;
    if (!running) startDeadlineUs_ = nowUs + START_WAIT_US;
    ScreenEffect effect;
    effect.kind = running ? ScreenEffectKind::BringAppForward : ScreenEffectKind::StartApp;
    effect.app = app;
    out.add(effect);
}

ScreenDirector::PutOutcome ScreenDirector::put(DeviceRef caller, const ScreenPut& write,
                                               uint32_t freshStreamId, uint64_t nowUs) noexcept {
    PutOutcome out;
    const Stream* const own = streamOf(caller);
    const bool asksForSelf = write.video == PictureTarget::Self || write.audio == SoundTarget::Self;
    if (asksForSelf && !write.viewer && (own == nullptr || own->id != write.keep)) {
        out.result = PutResult::ViewerNeeded;
        return out;
    }
    if (write.app && (*write.app >= MAX_APPS || !state_.apps[*write.app].installed)) {
        out.result = PutResult::UnknownApp;
        return out;
    }
    if (write.video == PictureTarget::Cast && write.cast == 0) {
        out.result = PutResult::UnknownTarget;
        return out;
    }
    // The last app has just exited, or nobody viewed anything: there is nothing to move.
    if (!write.app && !state_.app) return out;
    Move move;
    move.actor = caller;
    move.picture = pictureAfter(caller, write);
    move.route = write.audio ? routeAfterWrite(*write.audio, caller, move.picture)
                             : routeWithPictureAt(state_.route, move.picture);

    Stream replacement;
    const bool picture = move.picture.isDevice(caller);
    const bool sound = soundPlace(move.route, move.picture).isDevice(caller);
    // A sound that failed may be there again; this is what finds out.
    const bool failedBefore = soundFailed_;
    // Who brings the picture somewhere wants what goes with it.
    const bool bringsPicture =
        move.picture.kind != Place::Kind::None && move.picture != state_.picture;
    const bool asks = write.audio ? *write.audio != SoundTarget::None
                                  : bringsPicture && move.route.kind == SoundRouteKind::Picture;
    if (asks && hostSound_) soundFailed_ = false;
    const bool matchesOwnIdentity =
        own != nullptr &&
        (!write.viewer || (own->id == write.keep && write.viewer->port == own->baseViewer.port &&
                           write.viewer->salt == own->baseViewer.salt)) &&
        (write.keep == own->id ||
         (write.keep == 0 && !write.viewer && !write.video && !write.audio && !write.app));

    if ((picture || sound) && matchesOwnIdentity && write.quickSettings) {
        const QuickSettings mergedQs = mergeQuickSettings(own->quickSettings, *write.quickSettings);
        const ViewerDescriptor effectiveViewer = applyQuickSettings(
            own->baseViewer, mergedQs, isVirtualDisplayStrategy(host_.displayMode));
        const std::optional<VideoParams> newVideo =
            picture ? pickVideo(effectiveViewer, host_) : std::nullopt;
        if (picture && !newVideo) {
            soundFailed_ = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        const uint8_t newAudio = sound ? soundChannels(effectiveViewer) : uint8_t{0};
        if (!picture && sound && newAudio == 0) {
            soundFailed_ = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        bool needReplace = false;
        if (picture && own->params.video) {
            const bool codecOrChromaChanged = newVideo->codec != own->params.video->codec ||
                                              newVideo->chroma != own->params.video->chroma;
            needReplace = codecOrChromaChanged && !own->baseViewer.liveCodecSwitch;
        } else if (picture && !own->params.video) {
            needReplace = own->shape && *own->shape != *newVideo;
        }
        if (needReplace) {
            out.result = buildStream(own->baseViewer, mergedQs, caller, freshStreamId, picture,
                                     sound, replacement);
            if (out.result != PutResult::Ok) {
                soundFailed_ = failedBefore;
                return out;
            }
            move.replacement = &replacement;
        } else {
            move.liveUpdate = Move::LiveUpdate{mergedQs, effectiveViewer, newVideo};
        }
    } else if ((picture || sound) && !canKeep(own, write, picture)) {
        // With no viewer named the stream is one it could have kept, but for its shape.
        const ViewerDescriptor& baseViewer = write.viewer ? *write.viewer : own->baseViewer;
        const QuickSettings qs =
            write.quickSettings
                ? mergeQuickSettings(write.viewer ? QuickSettings{} : own->quickSettings,
                                     *write.quickSettings)
                : (write.viewer ? QuickSettings{} : own->quickSettings);
        out.result =
            buildStream(baseViewer, qs, caller, freshStreamId, picture, sound, replacement);
        if (out.result != PutResult::Ok) {
            soundFailed_ = failedBefore;
            return out;
        }
        move.replacement = &replacement;
    } else if (sound && !picture && !playsSound(move, {Place::Kind::Device, caller})) {
        soundFailed_ = failedBefore;
        out.result = PutResult::NothingPlayable;
        return out;
    }

    const State before = state_;
    relocate(move, out.effects);
    if (write.app) makeCurrent(*write.app, nowUs, out.effects);
    settle(before);
    out.asksForSound = asks;
    return out;
}

ScreenDirector::CloseOutcome ScreenDirector::closeApp(DeviceRef caller, std::optional<AppRef> app,
                                                      uint64_t nowUs, bool force) noexcept {
    CloseOutcome out;
    if (!app || *app >= MAX_APPS || !state_.apps[*app].installed) {
        out.result = CloseResult::UnknownApp;
        return out;
    }
    if (*app == DESKTOP_APP) {
        out.result = CloseResult::NotClosable;
        return out;
    }
    // Graceful requests deduplicate during the grace window; `force` always escalates.
    if (!force && state_.closing[*app] && nowUs < closeDeadlinesUs_[*app]) return out;
    const State before = state_;
    if (state_.apps[*app].running) {
        ScreenEffect effect;
        effect.kind = ScreenEffectKind::AskAppToClose;
        effect.app = *app;
        effect.force = force;
        out.effects.add(effect);
        state_.closing[*app] = true;
        state_.closeState[*app] = AppCloseState::Closing;
        closeDeadlinesUs_[*app] = nowUs + closeWaitUs_;
    } else if (state_.app == *app) {
        stopAll(EndReason::Closed, out.effects, caller);
        state_.app.reset();
        state_.starting = false;
        ScreenEffect cancel;
        cancel.kind = ScreenEffectKind::CancelAppStart;
        cancel.app = *app;
        cancel.force = force;
        out.effects.add(cancel);
    }
    settle(before);
    return out;
}

ScreenEffects ScreenDirector::appCloseRefused(AppRef app) noexcept {
    if (app >= MAX_APPS || app == DESKTOP_APP) return {};
    if (!state_.apps[app].running || state_.closeState[app] != AppCloseState::Closing) return {};
    const State before = state_;
    state_.closing[app] = false;
    state_.closeState[app] = AppCloseState::StillRunning;
    settle(before);
    return {};
}

void ScreenDirector::handleAppExited(uint64_t nowUs, bool userClosed, ScreenEffects& out) noexcept {
    exitGracePending_ = false;
    exitGraceDeadlineUs_ = 0;
    if (!userClosed && onGameExit_ == OnGameExit::Desktop) {
        state_.app = DESKTOP_APP;
        state_.starting = false;
        return;
    }
    if (!userClosed && onGameExit_ == OnGameExit::Launcher && launcherApp_ &&
        *launcherApp_ < MAX_APPS && *launcherApp_ != DESKTOP_APP &&
        state_.apps[*launcherApp_].installed && state_.app != *launcherApp_) {
        makeCurrent(*launcherApp_, nowUs, out);
        return;
    }
    stopAll(EndReason::AppExited, out);
    state_.app.reset();
    state_.starting = false;
}

ScreenEffects ScreenDirector::setApps(const AppPresences& apps, uint32_t revision) noexcept {
    ScreenEffects out;
    const State before = state_;
    const bool currentWasClosing =
        state_.app && *state_.app < MAX_APPS &&
        (state_.closing[*state_.app] || state_.closeState[*state_.app] != AppCloseState::None);
    state_.apps = apps;
    state_.appsRevision = revision;
    state_.apps[DESKTOP_APP] = {true, true};
    for (AppPresence& app : state_.apps) app.running = app.running && app.installed;
    for (size_t app = 0; app < MAX_APPS; app++) {
        if (!state_.apps[app].running) {
            state_.closing[app] = false;
            state_.closeState[app] = AppCloseState::None;
        }
    }
    if (state_.app) {
        const AppPresence& current = state_.apps[*state_.app];
        if (current.running) {
            state_.starting = false;
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0;
        } else if (!state_.starting || !current.installed) {
            if (!currentWasClosing && current.installed && exitGraceUs_ > 0 &&
                *state_.app != DESKTOP_APP) {
                // Absorb brief launcher-handoff gaps (e.g. Steam reaper -> game exe).
                exitGracePending_ = true;
            } else {
                handleAppExited(0, currentWasClosing, out);
            }
        }
    } else {
        exitGracePending_ = false;
        exitGraceDeadlineUs_ = 0;
    }
    settle(before);
    return out;
}

bool ScreenDirector::names(AppRef app) const noexcept {
    return state_.app == app ||
           (app < MAX_APPS &&
            (state_.closing[app] || state_.closeState[app] != AppCloseState::None)) ||
           std::any_of(state_.ended.begin(), state_.ended.end(),
                       [app](const Ended& e) { return e.device != 0 && e.app == app; });
}

ScreenEffects ScreenDirector::appStartFailed(AppRef app) noexcept {
    ScreenEffects out;
    if (state_.app != app || !state_.starting) return out;
    const State before = state_;
    stopAll(EndReason::LaunchFailed, out);
    state_.app.reset();
    state_.starting = false;
    settle(before);
    return out;
}

std::optional<QuickSettings> ScreenDirector::streamQuickSettings(uint32_t streamId) const noexcept {
    if (streamId == 0) return std::nullopt;
    for (const Stream& stream : state_.streams) {
        if (stream.id == streamId) return stream.quickSettings;
    }
    return std::nullopt;
}

uint32_t ScreenDirector::activeStreamOf(DeviceRef device) const noexcept {
    const Stream* s = streamOf(device);
    return s != nullptr ? s->id : 0U;
}

ScreenEffects ScreenDirector::setHostScreen(const HostScreen& host,
                                            uint32_t freshStreamId) noexcept {
    ScreenEffects out;
    host_ = host;
    if (state_.picture.kind != Place::Kind::Device) return out;
    const DeviceRef device = state_.picture.ref;
    const Stream* current = streamOf(device);
    if (current == nullptr) return out;
    const ViewerDescriptor effectiveViewer = applyQuickSettings(
        current->baseViewer, current->quickSettings, isVirtualDisplayStrategy(host_.displayMode));
    if (pickVideo(effectiveViewer, host_) == current->params.video) { return out; }
    const State before = state_;
    Move move;
    move.actor = device;
    move.picture = state_.picture;
    move.route = state_.route;
    Stream replacement;
    if (buildStream(current->baseViewer, current->quickSettings, device, freshStreamId, true,
                    state_.sound.isDevice(device), replacement) == PutResult::Ok) {
        move.replacement = &replacement;
        relocate(move, out);
        settle(before);
        return out;
    }
    return streamFailed(current->id, EndReason::EncoderFailed);
}

ScreenEffects ScreenDirector::setHostSound(bool available) noexcept {
    hostSound_ = available;
    return available ? ScreenEffects{} : soundFailed();
}

ScreenEffects ScreenDirector::soundFailed() noexcept {
    ScreenEffects out;
    soundFailed_ = true;
    if (state_.sound.kind == Place::Kind::None) return out;
    // A device that held it alone has nothing left to show or play.
    if (state_.route.kind == SoundRouteKind::Device) {
        return loseDevice(state_.route.holder, EndReason::CaptureFailed, false);
    }
    const State before = state_;
    Move move;
    move.picture = state_.picture;
    move.route = state_.route;
    relocate(move, out);
    settle(before);
    return out;
}

ScreenEffects ScreenDirector::loseDevice(DeviceRef device, EndReason reason,
                                         bool castToo) noexcept {
    ScreenEffects out;
    const State before = state_;
    const bool castGoes = castToo && device != 0 && state_.castSender == device;
    Move move;
    move.reason = reason;
    if (castGoes) move.castReason = EndReason::Stopped;
    if (!state_.picture.isDevice(device) && !castGoes) move.picture = state_.picture;
    move.route = routeAfterLoss(state_.route, device, move.picture);
    relocate(move, out);
    settle(before);
    return out;
}

ScreenEffects ScreenDirector::sessionEnded(DeviceRef device, EndReason reason) noexcept {
    return loseDevice(device, reason, false);
}

ScreenEffects ScreenDirector::deviceRemoved(DeviceRef device) noexcept {
    return loseDevice(device, EndReason::SessionClosed, true);
}

ScreenEffects ScreenDirector::streamFailed(uint32_t stream, EndReason reason) noexcept {
    const auto failed = std::find_if(state_.streams.begin(), state_.streams.end(),
                                     [stream](const Stream& s) { return s.id == stream; });
    if (stream == 0 || failed == state_.streams.end()) return {};
    return sessionEnded(failed->device, reason);
}

ScreenEffects ScreenDirector::castFailed(CastRef cast, EndReason reason) noexcept {
    ScreenEffects out;
    if (state_.picture != Place{Place::Kind::Cast, cast}) return out;
    const State before = state_;
    Move move;
    move.reason = reason;
    move.route = routeWithPictureAt(state_.route, move.picture);
    relocate(move, out);
    settle(before);
    return out;
}

ScreenEffects ScreenDirector::stopEverywhere(EndReason reason) noexcept {
    ScreenEffects out;
    const State before = state_;
    stopAll(reason, out);
    settle(before);
    return out;
}

ScreenEffects ScreenDirector::tick(uint64_t nowUs) noexcept {
    ScreenEffects out;
    const State before = state_;
    if (state_.starting && nowUs >= startDeadlineUs_) {
        state_.app = DESKTOP_APP;
        state_.starting = false;
    }
    if (exitGracePending_) {
        if (!state_.app || state_.apps[*state_.app].running) {
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0;
        } else if (exitGraceDeadlineUs_ == 0) {
            exitGraceDeadlineUs_ = nowUs + exitGraceUs_;
        } else if (nowUs >= exitGraceDeadlineUs_) {
            handleAppExited(nowUs, /*userClosed=*/false, out);
        }
    }
    for (size_t app = 0; app < MAX_APPS; app++) {
        if (state_.closing[app] && nowUs >= closeDeadlinesUs_[app]) {
            state_.closing[app] = false;
            state_.closeState[app] =
                state_.apps[app].running ? AppCloseState::StillRunning : AppCloseState::None;
        }
    }
    for (Ended& ended : state_.ended) {
        if (ended.device != 0 && ended.lapsesAtUs == 0) ended.lapsesAtUs = nowUs + ENDED_FOR_US;
    }
    const auto kept =
        std::remove_if(state_.ended.begin(), state_.ended.end(),
                       [nowUs](const Ended& e) { return e.device != 0 && nowUs >= e.lapsesAtUs; });
    std::fill(kept, state_.ended.end(), Ended{});
    settle(before);
    return out;
}

std::optional<uint64_t> ScreenDirector::nextDueUs() const noexcept {
    std::optional<uint64_t> due;
    const auto by = [&due](uint64_t atUs) { due = due ? std::min(*due, atUs) : atUs; };
    if (state_.starting) by(startDeadlineUs_);
    if (exitGracePending_) by(exitGraceDeadlineUs_);
    for (size_t app = 0; app < MAX_APPS; app++) {
        if (state_.closing[app]) by(closeDeadlinesUs_[app]);
    }
    for (const Ended& ended : state_.ended) {
        if (ended.device != 0) by(ended.lapsesAtUs);
    }
    return due;
}

void ScreenDirector::forgetDevice(DeviceRef device) noexcept {
    const State before = state_;
    clearEnded(device);
    settle(before);
}

ScreenView ScreenDirector::view(DeviceRef caller) const noexcept {
    const auto where = [caller](const Place& place) {
        switch (place.kind) {
        case Place::Kind::None:
            break;
        case Place::Kind::Device:
            return place.ref == caller ? Where::Self : Where::Other;
        case Place::Kind::Cast:
            return Where::Cast;
        }
        return Where::None;
    };
    ScreenView out;
    out.epoch = epoch_.current();
    out.apps = state_.apps;
    out.closing = state_.closing;
    out.closeState = state_.closeState;
    out.app = state_.app;
    out.appStarting = state_.starting;
    out.video = where(state_.picture);
    out.audio = where(state_.sound);
    out.soundRoute = state_.route.kind;
    if (state_.picture.kind == Place::Kind::Cast) out.cast = state_.picture.ref;
    out.castIsOwn = caller != 0 && caller == state_.castSender;
    if (const Stream* stream = streamOf(caller)) out.stream = {stream->id, stream->params};
    for (const Ended& ended : state_.ended) {
        if (ended.device != caller || caller == 0) continue;
        out.ended = {ended.reason, ended.what, ended.app, ended.epoch};
    }
    return out;
}

} // namespace satellite::screen
