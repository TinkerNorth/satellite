// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_projection_builder.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

LaneTelemetrySample readLaneTelemetry(const ScreenLane& lane,
                                      ScreenClock::time_point now) noexcept {
    LaneTelemetrySample s;
    const uint64_t laneUs = lane.clockUs(now);
    s.opened = lane.status.opened.load(std::memory_order_relaxed);
    s.bitsPerSecond = lane.status.bitsPerSecond.load(std::memory_order_relaxed);
    s.roundTripUs = lane.status.roundTripUs.load(std::memory_order_relaxed);
    if (lane.status.lossMeasured.load(std::memory_order_relaxed)) {
        s.lossPerMillion = lane.status.lossPerMillion.load(std::memory_order_relaxed);
    }
    s.framesSent = lane.status.framesSent.load(std::memory_order_relaxed);
    s.bytesSent = lane.status.bytesSent.load(std::memory_order_relaxed);
    s.captureUs = lane.status.captureUs.load(std::memory_order_relaxed);
    s.encodeUs = lane.status.encodeUs.load(std::memory_order_relaxed);
    s.hostQueueUs = lane.status.hostQueueUs.load(std::memory_order_relaxed);
    s.clientDecodeUs = lane.status.clientDecodeUs.load(std::memory_order_relaxed);
    s.clientPipelineUs = lane.status.clientPipelineUs.load(std::memory_order_relaxed);
    s.sentFps = lane.status.sentFrames.inLastSecond(laneUs);
    s.sentBitsPerSecond = lane.status.sentFrames.bitsInLastSecond(laneUs);
    s.orderedFps = lane.status.orderedFps.load(std::memory_order_relaxed);
    s.behind = lane.status.behind.load(std::memory_order_relaxed);
    return s;
}

CastSenderFigures readCastLaneTelemetry(const CastLane& lane,
                                        ScreenClock::time_point now) noexcept {
    CastSenderFigures sender;
    const uint64_t laneUs = lane.clockUs(now);
    sender.bitsPerSecond = lane.status.bitsPerSecond.load(std::memory_order_relaxed);
    sender.sentBitsPerSecond = lane.status.sentFrames.bitsInLastSecond(laneUs);
    sender.roundTripUs = lane.status.roundTripUs.load(std::memory_order_relaxed);
    if (lane.status.lossMeasured.load(std::memory_order_relaxed)) {
        sender.lossPerMillion = lane.status.lossPerMillion.load(std::memory_order_relaxed);
    }
    sender.framesSent = lane.status.framesSent.load(std::memory_order_relaxed);
    sender.bytesSent = lane.status.bytesSent.load(std::memory_order_relaxed);
    sender.captureUs = lane.status.captureUs.load(std::memory_order_relaxed);
    sender.encodeUs = lane.status.encodeUs.load(std::memory_order_relaxed);
    sender.hostQueueUs = lane.status.hostQueueUs.load(std::memory_order_relaxed);
    sender.hdr10 = lane.status.hdr10.load(std::memory_order_relaxed);
    sender.sentFps = lane.status.sentFrames.inLastSecond(laneUs);
    sender.orderedFps = lane.status.orderedFps.load(std::memory_order_relaxed);
    sender.behind = lane.status.behind.load(std::memory_order_relaxed);
    return sender;
}

void enrichMultiStreamView(DomainMultiStreamView& view, const ScreenLibraryCatalog& catalog,
                           const std::map<CastRef, CastDevice>& castKnown) {
    for (SessionSummary& sum : view.sessions) {
        if (sum.activeApp) {
            const FoundApp& app = catalog.entryLocked(*sum.activeApp);
            sum.activeAppId = app.id;
            sum.activeAppName = app.name;
        }
        if (sum.includesCast && sum.castRef != 0U) {
            if (const auto cit = castKnown.find(sum.castRef); cit != castKnown.end()) {
                sum.castTargetName = cit->second.name;
            }
        }
    }
}

namespace {

std::string resolveActiveSessionMode(const ScreenView& view, const ScreenLibraryCatalog& catalog,
                                     std::optional<SessionModeKind> overrideMode,
                                     SessionModeKind settingsMode) {
    const SessionModeKind cfgMode = overrideMode.value_or(settingsMode);
    if (cfgMode == SessionModeKind::Game) { return "game"; }
    if (cfgMode == SessionModeKind::Desktop) { return "desktop"; }
    if (!view.app || *view.app == DESKTOP_APP) { return "desktop"; }
    const FoundApp& app = catalog.entryLocked(*view.app);
    return app.sessionModeHint == "desktop" ? "desktop" : "game";
}

} // namespace

ScreenDocument buildScreenDocument(const ScreenDocumentContext& ctx) {
    ScreenDocument out;
    out.view = projectLegacyScreenView(ctx.domain, ctx.callerRef);
    out.apps = ctx.catalog.shownAppsLocked(out.view);
    if (out.view.app) { out.app = ctx.catalog.entryLocked(*out.view.app); }
    if (out.view.ended && out.view.ended->app) {
        out.endedApp = ctx.catalog.entryLocked(*out.view.ended->app).id;
    }
    if (const auto cast = ctx.castKnown.find(out.view.cast); cast != ctx.castKnown.end()) {
        out.cast = cast->second;
    }

    const HostCapabilitiesState& caps = ctx.domain.capabilities();
    out.capturedAudioChannels = caps.capturedAudioChannels;
    out.audioRecovering = caps.audioRecovering;
    out.soundStrategyLocked = caps.soundStrategyLocked;

    if (out.view.stream) {
        const uint32_t sid = out.view.stream->id;
        const StreamCredentials* cred = ctx.laneCoord.findCredentialsLocked(sid);
        const StreamEntry* entry = ctx.domain.findStream(sid);
        if (cred != nullptr && entry != nullptr) {
            out.salt = cred->salt;
            out.viewerTag = cred->viewerTag;
            out.port = ctx.laneCoord.port();
            if (out.view.stream->params.video) { out.captureStrategy = ctx.captureStrategy; }
            const SoundStrategy activeSoundStrat =
                effectiveSoundStrategyFor(ctx.capInputs, entry->quickSettings.soundStrategy);
            out.soundStrategyActive = activeSoundStrat;

            StreamTelemetry tel;
            if (entry->params.video) {
                tel.codec = entry->params.video->codec;
                tel.hdr10 = entry->params.video->hdr10;
                tel.displayMode = entry->params.video->displayMode;
            }
            tel.strategyActive =
                effectiveDisplayStrategyFor(ctx.capInputs, entry->quickSettings.displayStrategy);
            tel.soundStrategyActive = activeSoundStrat;
            tel.encoderName = ctx.capInputs.encoderName;
            tel.softwareEncoder = ctx.capInputs.softwareEncoder;
            if (const ScreenLane* lane = ctx.laneCoord.lanes().find(sid)) {
                const LaneTelemetrySample sample = readLaneTelemetry(*lane, ctx.now);
                tel.captureUs = sample.captureUs;
                tel.encodeUs = sample.encodeUs;
                tel.hostQueueUs = sample.hostQueueUs;
                tel.networkRttUs = sample.roundTripUs;
                tel.clientDecodeUs = sample.clientDecodeUs;
                tel.clientPipelineUs = sample.clientPipelineUs;
                tel.fps = sample.sentFps;
                tel.bitrateBps = sample.sentBitsPerSecond;
                tel.targetBitrateBps = sample.bitsPerSecond;
                tel.lossPerMillion = sample.lossPerMillion;
            }
            out.telemetry = std::move(tel);
        }
    }

    out.sessionMode = resolveActiveSessionMode(out.view, ctx.catalog, ctx.sessionModeOverride,
                                               ctx.settingsSessionMode);
    out.onGameExit = ctx.onGameExitOverride.value_or(ctx.settingsOnGameExit);
    out.cursorSeparate = out.view.stream && out.view.stream->params.video &&
                         out.view.stream->params.video->cursorChannel;
    out.refreshMultiplier = ctx.refreshMultiplier;
    out.hdrMode = ctx.hdrMode;
    // ERR-WIRE-09: GET /api/screen ALWAYS projects caller-own streams ONLY (never peers).
    out.callerIsAdmin = false;
    out.multiStreamView = projectClientScreenMultiStream(ctx.domain, ctx.callerRef, ctx.callerRole);
    enrichMultiStreamView(out.multiStreamView, ctx.catalog, ctx.castKnown);
    out.multiStream = out.multiStreamView.snapshot;
    return out;
}

ScreenOverview buildScreenOverview(const ScreenOverviewContext& ctx) {
    ScreenOverview out;
    out.allowed = ctx.allowed;
    out.support = ctx.support;
    out.portInSettings = ctx.portInSettings;
    out.reason = ctx.reason;
    out.soundReason = ctx.soundReason;
    out.screen = ctx.hostScreen;
    out.encoder = ctx.encoderName;
    out.captureStrategy = ctx.captureStrategy;
    out.softwareEncoder = ctx.softwareEncoder;
    out.fedoraStockMesa = ctx.fedoraStockMesa;
    out.canChooseScreen = ctx.canChooseScreen;
    out.unavailable = ctx.unavailable;
    out.soundUnavailable = ctx.soundUnavailable;
    out.soundOutput = ctx.soundOutput;

    DisplayStrategyDecision displayDecision{};
    SoundStrategyDecision soundDecision{};
    recomputeStrategyDecisions(ctx.capInputs, displayDecision, soundDecision);
    out.displayStrategyConfigured = displayDecision.configured;
    out.displayStrategyActive =
        ctx.domain.capabilities().activeDisplayStrategy != DisplayStrategy::Auto
            ? ctx.domain.capabilities().activeDisplayStrategy
            : displayDecision.active;
    out.strategies = displayDecision.strategies;
    out.virtualDisplayDriver = ctx.capInputs.virtualDisplayDriver;
    out.matchClientMode = ctx.capInputs.configuredMatchClientMode;
    out.refreshMultiplier = ctx.capInputs.configuredRefreshMultiplier;
    out.blankPhysicalSupported = ctx.capInputs.blankPhysicalSupported;
    out.blankPhysicalEnabled = ctx.capInputs.configuredBlankPhysicalMonitors;
    out.physicalMonitorsBlanked = ctx.physicalMonitorsBlanked;
    out.blankConfirmPending = ctx.blankConfirmPending;
    out.blankConfirmRemainingMs = ctx.blankConfirmRemainingMs;
    out.hdrMode = ctx.capInputs.configuredHdrMode;
    out.hdr10Supported = ctx.capInputs.hdr10Supported;
    out.physicalDisplayId = ctx.physicalDisplayId;
    out.displays = ctx.capInputs.displays;
    out.soundStrategyConfigured = soundDecision.configured;
    out.soundStrategyActive = soundDecision.active;
    out.soundStrategies = soundDecision.strategies;
    out.soundFallbackFromMuteGuard = soundDecision.fallbackFromMuteGuard;
    out.soundPeriodMs = soundDecision.periodMs;
    out.capturedAudioChannels = ctx.domain.capabilities().capturedAudioChannels;
    out.audioRecovering = ctx.domain.capabilities().audioRecovering;
    out.soundStrategyLocked = ctx.domain.capabilities().soundStrategyLocked;
    out.sendBufferBytes = ctx.sendBufferBytes;
    out.port = ctx.laneCoord.port();

    const ScreenView state = projectLegacyScreenView(ctx.domain, 0U);
    out.apps = ctx.catalog.shownAppsLocked(state);
    if (state.app) { out.app = ctx.catalog.entryLocked(*state.app); }
    out.appStarting = state.appStarting;
    const ScreenPlaces places = ctx.domain.legacyPlaces();
    out.picture = ctx.resolveSpot(places.picture, places.castSender);
    out.sound = ctx.resolveSpot(places.sound, places.castSender);
    out.soundRoute = state.soundRoute;

    for (const ManagedStream& ms : ctx.domain.managedStreams()) {
        const StreamEntry& entry = ms.entry;
        if (entry.transport != StreamTransport::NativeUdp) { continue; }
        const StreamCredentials* cred = ctx.laneCoord.findCredentialsLocked(entry.streamId);
        if (cred == nullptr) { continue; }

        ScreenOverview::Viewer viewer;
        const ScreenOverview::Spot device =
            ctx.resolveSpot({Place::Kind::Device, cred->device}, 0U);
        viewer.deviceId = device.deviceId;
        viewer.name = device.name;
        viewer.stream = entry.streamId;
        viewer.params = entry.params;
        if (const ScreenLane* lane = ctx.laneCoord.lanes().find(entry.streamId)) {
            const LaneTelemetrySample sample = readLaneTelemetry(*lane, ctx.now);
            viewer.opened = sample.opened;
            viewer.bitsPerSecond = sample.bitsPerSecond;
            viewer.roundTripUs = sample.roundTripUs;
            viewer.lossPerMillion = sample.lossPerMillion;
            viewer.framesSent = sample.framesSent;
            viewer.bytesSent = sample.bytesSent;
            viewer.captureUs = sample.captureUs;
            viewer.encodeUs = sample.encodeUs;
            viewer.hostQueueUs = sample.hostQueueUs;
            viewer.clientDecodeUs = sample.clientDecodeUs;
            viewer.clientPipelineUs = sample.clientPipelineUs;
            viewer.sentFps = sample.sentFps;
            viewer.sentBitsPerSecond = sample.sentBitsPerSecond;
            viewer.orderedFps = entry.params.video
                                    ? std::min(sample.orderedFps, entry.params.video->fps)
                                    : sample.orderedFps;
            viewer.behind = sample.behind;
        }
        viewer.strategyActive = out.displayStrategyActive;
        viewer.soundStrategyActive =
            effectiveSoundStrategyFor(ctx.capInputs, entry.quickSettings.soundStrategy);
        out.viewers.push_back(std::move(viewer));
    }

    if (const auto cast = ctx.castKnown.find(state.cast); cast != ctx.castKnown.end()) {
        out.cast = cast->second;
        CastPicture pic = ctx.castPicture.value_or(CastPicture{});
        if (const CastLane* lane = ctx.laneCoord.lanes().cast()) {
            pic.sender = readCastLaneTelemetry(*lane, ctx.now);
        }
        out.castPicture = std::move(pic);
    }
    out.castDevices = ctx.castSearch;
    out.castFailure = ctx.castFailure;
    out.multiStreamView = projectAdminOverview(ctx.domain);
    enrichMultiStreamView(out.multiStreamView, ctx.catalog, ctx.castKnown);
    out.multiStream = out.multiStreamView.snapshot;
    return out;
}

} // namespace satellite::screen
