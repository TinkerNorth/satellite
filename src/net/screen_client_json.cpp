// SPDX-License-Identifier: LGPL-3.0-or-later

// Client-facing screen JSON serializers (state, library, cast targets,
// v8 streams roster, displays).
#include "net/screen_json_internal.h"

#include "core/hex.h"

namespace satellite::screen {

namespace {

JsonOut placeJson(Where where, const std::optional<CastDevice>& cast) {
    JsonOut j;
    j["on"] = detail::whereName(where);
    if (where == Where::Cast && cast) {
        j["target"] = cast->target;
        j["name"] = cast->name;
    }
    return j;
}

JsonOut streamJson(const ScreenDocument& document) {
    if (!document.view.stream) return nullptr;
    const StreamParams& params = document.view.stream->params;
    JsonOut j;
    j["id"] = document.view.stream->id;
    j["port"] = document.port;
    j["salt"] = hexEncode(document.salt.data(), document.salt.size());
    j["viewerTag"] = hexEncode(document.viewerTag.data(), document.viewerTag.size());
    j["aead"] = detail::cipherName(params.cipher);
    if (params.video) j["video"] = detail::videoJson(*params.video);
    if (params.audioChannels != 0) {
        j["audio"] = detail::audioJson(params.audioChannels, document.soundStrategyActive,
                                       document.capturedAudioChannels, document.audioRecovering,
                                       document.soundStrategyLocked);
    }
    j["reportEveryFrames"] = params.reportEveryFrames;
    j["maxFrameBytes"] = STREAM_MAX_FRAME_BYTES;
    if (params.video && document.captureStrategy) {
        j["captureStrategy"] = captureStrategyName(*document.captureStrategy);
    }
    if (document.telemetry) j["telemetry"] = detail::telemetryJson(*document.telemetry);
    return j;
}

JsonOut endedJson(const ScreenDocument& document) {
    if (!document.view.ended) return nullptr;
    JsonOut j;
    j["reason"] = endReasonName(document.view.ended->reason);
    j["what"] = detail::endedWhatName(document.view.ended->what);
    j["app"] = nullptr;
    if (!document.endedApp.empty()) j["app"] = document.endedApp;
    j["epoch"] = document.view.ended->epoch;
    return j;
}

JsonOut registryDisplayJson(const DisplaySourceState& d, bool includeFriendlyName) {
    JsonOut j;
    j["id"] = d.sourceId;
    j["kind"] = displaySourceKindName(d.kind);
    j["label"] = d.label;
    if (includeFriendlyName && !d.friendlyName.empty()) j["friendlyName"] = d.friendlyName;
    j["width"] = d.width;
    j["height"] = d.height;
    j["refreshHz"] = d.refreshHz;
    j["hdr10"] = d.hdr10;
    j["primary"] = d.primary;
    j["attachCount"] = d.attachCount;
    return j;
}

JsonOut sessionSummaryJson(const SessionSummary& s) {
    JsonOut j;
    j["displayId"] = s.displayId;
    j["displayLabel"] = s.displayLabel;
    j["displayKind"] = displaySourceKindName(s.displayKind);
    if (!s.activeAppId.empty()) {
        JsonOut app;
        app["id"] = s.activeAppId;
        app["name"] = s.activeAppName;
        app["state"] = s.appStarting ? "starting" : "running";
        j["activeApp"] = std::move(app);
    } else {
        j["activeApp"] = nullptr;
    }
    j["viewerCount"] = s.viewerCount;
    j["joinable"] = s.joinable;
    j["isOwn"] = s.isOwn;
    j["hasAudio"] = s.hasAudio;
    j["includesCast"] = s.includesCast;
    if (s.includesCast && !s.castTargetName.empty()) {
        j["castTargetName"] = s.castTargetName;
    } else {
        j["castTargetName"] = nullptr;
    }
    return j;
}

} // namespace

namespace detail {

JsonOut multiStreamViewJson(const DomainMultiStreamView& view, bool adminView) {
    const StreamRegistrySnapshot& snap = view.snapshot;
    JsonOut j;
    j["supported"] = view.supported;
    j["callerRole"] = deviceRoleName(view.callerRole);
    j["maxStreams"] = snap.maxStreams;
    j["maxCastLanes"] = snap.maxCastLanes;
    j["maxVirtualDisplays"] = snap.maxVirtualDisplays;
    j["activeVirtualDisplays"] = snap.activeVirtualDisplays;
    j["activeStreamCount"] = view.activeStreamCount;
    j["activeViewerCount"] = view.activeViewerCount;
    j["activeVideoStreams"] = view.activeVideoStreams;
    j["otherActiveVideoStreams"] = view.otherActiveVideoStreams;
    j["canJoinActiveStream"] = view.canJoinActiveStream;
    j["canStartSeparateScreen"] = view.canStartSeparateScreen;
    j["canCreateVirtualDisplay"] = view.canCreateVirtualDisplay;
    j["hasUnusedPhysicalDisplay"] = view.hasUnusedPhysicalDisplay;
    if (const char* reason = separateScreenReasonName(view.separateScreenReason);
        reason != nullptr && reason[0] != '\0') {
        j["separateScreenReason"] = reason;
    } else {
        j["separateScreenReason"] = nullptr;
    }
    if (const char* vdReason = separateScreenReasonName(view.virtualDisplayUnavailableReason);
        vdReason != nullptr && vdReason[0] != '\0') {
        j["virtualDisplayUnavailableReason"] = vdReason;
    } else {
        j["virtualDisplayUnavailableReason"] = nullptr;
    }
    j["panicMutedGuests"] = snap.panicMutedGuests;
    j["capturedAudioChannels"] = view.capturedAudioChannels;
    JsonOut streams = JsonOut::array();
    for (const StreamEntry& s : snap.streams) { streams.push_back(streamEntryJson(s, adminView)); }
    j["streams"] = std::move(streams);
    JsonOut displays = JsonOut::array();
    for (const DisplaySourceState& d : snap.displays) {
        displays.push_back(registryDisplayJson(d, adminView));
    }
    j["displays"] = std::move(displays);
    JsonOut sessions = JsonOut::array();
    for (const SessionSummary& s : view.sessions) { sessions.push_back(sessionSummaryJson(s)); }
    j["sessions"] = std::move(sessions);
    return j;
}

} // namespace detail

JsonOut streamEntryJson(const StreamEntry& entry, bool includeOwnerName) {
    JsonOut j;
    j["streamId"] = entry.streamId;
    j["transport"] = streamTransportName(entry.transport);
    j["state"] = streamLifecycleName(entry.state);
    j["ownerRole"] = deviceRoleName(entry.ownerRole);
    if (includeOwnerName) {
        j["deviceId"] = entry.ownerDeviceId;
        j["deviceName"] = entry.ownerDeviceName;
    }
    j["displaySourceId"] = entry.displaySourceId;
    j["displayKind"] = displaySourceKindName(entry.displayKind);
    j["hasVideo"] = entry.hasVideo;
    j["hasAudio"] = entry.hasAudio;
    j["inputPolicy"] = inputControlModeName(entry.inputPolicy.mode);
    j["audioRoute"] = audioRouteModeName(entry.audioRoute);
    j["audioSource"] = audioSourceKindName(entry.audioSource);
    j["soundStrategy"] = soundStrategyName(entry.soundStrategy);
    j["audioChannels"] = entry.audioChannels;
    if (entry.params.video) j["video"] = detail::videoJson(*entry.params.video);
    if (!entry.degradationReason.empty()) j["degradationReason"] = entry.degradationReason;
    j["softwareEncoder"] = entry.softwareEncoder;
    return j;
}

JsonOut streamsRosterJson(const DomainMultiStreamView& view, bool adminView) {
    JsonOut j = detail::multiStreamViewJson(view, adminView);
    j["epoch"] = view.snapshot.epoch;
    return j;
}

JsonOut displaysResponseJson(const DomainMultiStreamView& view,
                             const VirtualDisplayDriverInfo& driver, bool includeFriendlyName) {
    const StreamRegistrySnapshot& snap = view.snapshot;
    JsonOut j;
    j["epoch"] = snap.epoch;
    j["maxVirtualDisplays"] = snap.maxVirtualDisplays;
    j["activeVirtualDisplays"] = snap.activeVirtualDisplays;
    j["canStartSeparateScreen"] = view.canStartSeparateScreen;
    j["canCreateVirtualDisplay"] = view.canCreateVirtualDisplay;
    j["hasUnusedPhysicalDisplay"] = view.hasUnusedPhysicalDisplay;
    if (const char* reason = separateScreenReasonName(view.separateScreenReason);
        reason != nullptr && reason[0] != '\0') {
        j["separateScreenReason"] = reason;
    } else {
        j["separateScreenReason"] = nullptr;
    }
    if (const char* vdReason = separateScreenReasonName(view.virtualDisplayUnavailableReason);
        vdReason != nullptr && vdReason[0] != '\0') {
        j["virtualDisplayUnavailableReason"] = vdReason;
    } else {
        j["virtualDisplayUnavailableReason"] = nullptr;
    }
    j["virtualDisplayDriver"] = detail::vdisplayDriverJson(driver);
    JsonOut displays = JsonOut::array();
    for (const DisplaySourceState& d : snap.displays) {
        displays.push_back(registryDisplayJson(d, includeFriendlyName));
    }
    j["displays"] = std::move(displays);
    return j;
}

JsonOut displaysResponseJson(const StreamRegistrySnapshot& snap,
                             const VirtualDisplayDriverInfo& driver) {
    DomainMultiStreamView view;
    view.snapshot = snap;
    return displaysResponseJson(view, driver, false);
}

JsonOut screenStateJson(const ScreenDocument& document, const std::string& desktopName) {
    const ScreenView& view = document.view;
    JsonOut j;
    j["epoch"] = view.epoch;
    j["sessionMode"] = document.sessionMode;
    j["onGameExit"] = onGameExitName(document.onGameExit);
    j["cursorSeparate"] = document.cursorSeparate;
    if (document.captureStrategy) {
        j["captureStrategy"] = captureStrategyName(*document.captureStrategy);
    }
    JsonOut gm;
    gm["dpiScale"] = 1.0;
    gm["refreshMultiplier"] = refreshMultiplierName(document.refreshMultiplier);
    gm["hdrMode"] = hdrModeName(document.hdrMode);
    gm["onGameExit"] = onGameExitName(document.onGameExit);
    j["gameModeSettings"] = std::move(gm);
    j["apps"] = detail::appsJson(document.apps, desktopName);
    j["app"] = detail::currentAppJson(document.app, view.appStarting);
    j["video"] = placeJson(view.video, document.cast);
    if (view.video == Where::Cast) j["video"]["sentBy"] = view.castIsOwn ? "self" : "other";
    j["audio"] = placeJson(view.audio, document.cast);
    j["audio"]["route"] = detail::routeName(view.soundRoute);
    if (view.stream) j["stream"] = streamJson(document);
    j["ended"] = endedJson(document);
    j["protocolVersion"] = PROTOCOL_VERSION;
    j["multiStream"] = detail::multiStreamViewJson(document.multiStreamView, false);
    return j;
}

JsonOut screenLibraryJson(const LibraryDocument& library, const std::string& desktopName) {
    JsonOut j;
    j["epoch"] = library.epoch;
    j["catalogVersion"] = library.catalogVersion;
    JsonOut arr = JsonOut::array();
    for (const FoundApp& app : library.apps) {
        arr.push_back(detail::libraryAppJson(app, desktopName));
    }
    j["apps"] = std::move(arr);
    return j;
}

JsonOut castTargetsJson(const CastSearch& search) {
    JsonOut j;
    j["searching"] = search.searching;
    j["targets"] = JsonOut::array();
    for (const CastDevice& device : search.found) {
        j["targets"].push_back(detail::castDeviceJson(device));
    }
    return j;
}

} // namespace satellite::screen
