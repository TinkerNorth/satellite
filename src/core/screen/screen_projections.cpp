// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/screen_projections.h"

namespace satellite::screen {

namespace {

std::vector<SessionSummary> buildSessionSummaries(const ScreenDomain& domain, DeviceRef caller) {
    std::vector<SessionSummary> sessions;
    sessions.reserve(domain.displays().size());
    for (const DisplaySourceState& d : domain.displays()) {
        uint32_t viewerCount = 0U;
        bool isOwn = false;
        bool hasAudio = false;
        bool includesCast = false;
        CastRef castRef = 0U;
        std::optional<AppRef> activeApp;
        for (const ManagedStream& ms : domain.managedStreams()) {
            const StreamEntry& s = ms.entry;
            if (!s.hasVideo || s.displaySourceId != d.sourceId) continue;
            ++viewerCount;
            if (caller != 0U && s.ownerDevice == caller) isOwn = true;
            if (s.hasAudio) hasAudio = true;
            if (s.transport == StreamTransport::CastWebRtc) {
                includesCast = true;
                castRef = s.castRef;
            }
            if (!activeApp && s.app) activeApp = s.app;
        }
        if (viewerCount == 0U) continue;
        if (!activeApp) activeApp = domain.currentApp();

        SessionSummary sum;
        sum.displayId = d.sourceId;
        sum.displayLabel = d.label; // Always "Display N" or "Virtual Display N" (ERR-WIRE-06)
        sum.displayKind = d.kind;
        sum.activeApp = activeApp;
        sum.appStarting = domain.appStarting();
        sum.viewerCount = viewerCount;
        sum.joinable = true;
        sum.isOwn = isOwn;
        sum.hasAudio = hasAudio;
        sum.includesCast = includesCast;
        sum.castRef = castRef;
        sessions.push_back(std::move(sum));
    }
    return sessions;
}

DomainMultiStreamView buildMultiStreamProjection(const ScreenDomain& domain, DeviceRef caller,
                                                 DeviceRole callerRole,
                                                 bool includePeerStreamsForAdmin) {
    DomainMultiStreamView view;
    view.supported = true;
    view.callerRole = callerRole;

    const uint32_t activeVirt = domain.activeVirtualDisplayCount();
    bool hasUnusedPhysical = false;
    for (const DisplaySourceState& d : domain.displays()) {
        if (d.kind == DisplaySourceKind::Physical && d.attachCount == 0U) {
            hasUnusedPhysical = true;
            break;
        }
    }
    view.hasUnusedPhysicalDisplay = hasUnusedPhysical;
    view.virtualDisplayUnavailableReason =
        domain.capabilities().virtualDisplayUnavailableReason(activeVirt);
    view.canCreateVirtualDisplay =
        (view.virtualDisplayUnavailableReason == SeparateScreenReason::None);
    view.canStartSeparateScreen = view.canCreateVirtualDisplay || view.hasUnusedPhysicalDisplay;
    view.separateScreenReason =
        domain.capabilities().separateScreenReason(activeVirt, view.hasUnusedPhysicalDisplay);
    view.capturedAudioChannels = domain.capabilities().capturedAudioChannels;

    uint32_t videoStreams = 0U;
    uint32_t otherVideoStreams = 0U;
    for (const ManagedStream& ms : domain.managedStreams()) {
        const StreamEntry& s = ms.entry;
        if (s.hasVideo) {
            ++videoStreams;
            if (caller == 0U || s.ownerDevice != caller) { ++otherVideoStreams; }
        }
    }
    view.activeStreamCount = static_cast<uint32_t>(domain.managedStreams().size());
    view.activeViewerCount = static_cast<uint32_t>(domain.managedStreams().size());
    view.activeVideoStreams = videoStreams;
    view.otherActiveVideoStreams = otherVideoStreams;
    view.canJoinActiveStream =
        videoStreams > 0U && domain.managedStreams().size() < MAX_ACTIVE_STREAMS;

    StreamRegistrySnapshot& snap = view.snapshot;
    snap.epoch = domain.currentEpoch();
    snap.panicMutedGuests = domain.panicMutedGuests();
    snap.maxVirtualDisplays = domain.capabilities().maxVirtualDisplays;
    snap.activeVirtualDisplays = activeVirt;

    snap.displays.reserve(domain.displays().size());
    for (DisplaySourceState d : domain.displays()) {
        if (callerRole != DeviceRole::Admin) {
            // D-66: scrub friendly OS hardware monitor names for Guest callers.
            d.friendlyName = d.label;
        }
        snap.displays.push_back(std::move(d));
    }

    for (const ManagedStream& ms : domain.managedStreams()) {
        const StreamEntry& s = ms.entry;
        const bool isAdminRoster = (includePeerStreamsForAdmin && callerRole == DeviceRole::Admin);
        if (isAdminRoster || (caller != 0U && s.ownerDevice == caller)) {
            snap.streams.push_back(s);
        }
    }

    view.sessions = buildSessionSummaries(domain, caller);
    return view;
}

} // namespace

ScreenView projectLegacyScreenView(const ScreenDomain& domain, DeviceRef caller) noexcept {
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
    out.epoch = domain.currentEpoch();
    out.apps = domain.apps();
    out.closing = domain.closingApps();
    out.closeState = domain.closeStates();
    out.app = domain.currentApp();
    out.appStarting = domain.appStarting();
    out.video = where(domain.legacyPicturePlace());
    out.audio = where(domain.legacySoundPlace());
    out.soundRoute = domain.legacySoundRoute().kind;
    if (domain.legacyPicturePlace().kind == Place::Kind::Cast) {
        out.cast = domain.legacyPicturePlace().ref;
    }
    out.castIsOwn = caller != 0U && caller == domain.legacyCastSender();
    if (const StreamEntry* own = domain.findDevicePrimaryStream(caller)) {
        out.stream = {own->streamId, own->params};
    }
    out.ended = domain.latestEndedFor(caller);
    return out;
}

DomainMultiStreamView projectClientScreenMultiStream(const ScreenDomain& domain, DeviceRef caller,
                                                     DeviceRole callerRole) {
    // ERR-WIRE-06: GET /api/screen `multiStream.streams[]` is ALWAYS caller-own only!
    return buildMultiStreamProjection(domain, caller, callerRole,
                                      /*includePeerStreamsForAdmin=*/false);
}

DomainMultiStreamView projectStreamsRoster(const ScreenDomain& domain, DeviceRef caller,
                                           DeviceRole callerRole) {
    // ERR-WIRE-09: GET /api/screen/streams exposes full roster to Admin, own-only to Guest.
    return buildMultiStreamProjection(domain, caller, callerRole,
                                      /*includePeerStreamsForAdmin=*/true);
}

DomainMultiStreamView projectAdminOverview(const ScreenDomain& domain) {
    return buildMultiStreamProjection(domain, 0U, DeviceRole::Admin,
                                      /*includePeerStreamsForAdmin=*/true);
}

} // namespace satellite::screen
