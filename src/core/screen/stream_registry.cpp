// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_registry.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

constexpr std::array<uint32_t, 19> BITRATE_BUCKETS_MBPS = {
    4U, 5U, 6U, 8U, 10U, 12U, 15U, 19U, 24U, 30U, 38U, 48U, 60U, 75U, 95U, 120U, 150U, 200U, 250U,
};

std::string virtualSourceIdFor(std::string_view deviceId, uint32_t streamId) {
    if (!deviceId.empty()) return "virtual:" + std::string(deviceId);
    return "virtual:stream-" + std::to_string(streamId);
}

bool inputModeRankAtMost(InputControlMode target, InputControlMode current) noexcept {
    return static_cast<uint8_t>(target) <= static_cast<uint8_t>(current);
}

EncodeProfileKey makeProfileKey(uint32_t displayKey, const VideoParams& video,
                                const QuickSettings& qs) noexcept {
    EncodeProfileKey k;
    k.displaySourceKey = displayKey;
    k.codec = video.codec;
    k.width = video.width;
    k.height = video.height;
    k.fps = video.fps;
    k.hdr10 = video.hdr10;
    k.chroma = video.chroma;
    const uint64_t bps = qs.maxBitrateKbps && *qs.maxBitrateKbps > 0U
                             ? static_cast<uint64_t>(*qs.maxBitrateKbps) * 1000ULL
                             : 20'000'000ULL;
    k.bitrateBucketMbps = quantizeBitrateBucketMbps(bps);
    return k;
}

std::optional<StreamParams> resolveStreamParams(const HostScreen& host,
                                                const ViewerDescriptor& baseViewer,
                                                bool hostSoundAvailable, bool wantsVideo,
                                                bool wantsAudio, const QuickSettings& qs,
                                                bool virtualDisplayActive) noexcept {
    const ViewerDescriptor effective = applyQuickSettings(baseViewer, qs, virtualDisplayActive);
    StreamParams out;
    out.cipher = pickCipher(effective, host);
    out.reportEveryFrames = pickReportEveryFrames(effective.link);
    out.viewerPort = effective.port;
    if (wantsVideo) {
        out.video = pickVideo(effective, host);
        if (!out.video.has_value()) return std::nullopt;
    }
    if (wantsAudio && hostSoundAvailable) { out.audioChannels = pickAudioChannels(effective); }
    if (!out.video.has_value() && out.audioChannels == 0U) return std::nullopt;
    return out;
}

} // namespace

uint32_t quantizeBitrateBucketMbps(uint64_t bps) noexcept {
    const uint64_t mbps = (bps + 500'000ULL) / 1'000'000ULL;
    uint32_t best = BITRATE_BUCKETS_MBPS.front();
    uint64_t bestDiff = mbps > best ? (mbps - best) : (static_cast<uint64_t>(best) - mbps);
    for (const uint32_t candidate : BITRATE_BUCKETS_MBPS) {
        const uint64_t diff =
            mbps > candidate ? (mbps - candidate) : (static_cast<uint64_t>(candidate) - mbps);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = candidate;
        }
    }
    return best;
}

void StreamRegistry::setConfig(const StreamRegistryConfig& cfg) noexcept {
    config_ = cfg;
    config_.maxVirtualDisplays =
        std::clamp<uint32_t>(cfg.maxVirtualDisplays, 1U, HARD_MAX_VIRTUAL_DISPLAYS);
}

void StreamRegistry::syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical) {
    // Keep all active virtual displays intact; replace physical display rows while
    // preserving live attachCounts for displays that are still present.
    std::vector<DisplaySourceState> next;
    next.reserve(std::min<size_t>(MAX_DISPLAY_SOURCES, physical.size() + displays_.size()));

    size_t idx = 0U;
    for (const DisplayDescriptor& d : physical) {
        if (d.isVirtual || d.id.empty()) continue;
        if (next.size() >= MAX_DISPLAY_SOURCES) break;
        DisplaySourceState s;
        s.sourceId = d.id;
        s.displayKey = displayKeyFromId(d.id);
        s.kind = DisplaySourceKind::Physical;
        s.label = d.label.empty() ? ("Display " + std::to_string(++idx)) : d.label;
        s.friendlyName = d.friendlyName.empty() ? s.label : d.friendlyName;
        s.width = d.width;
        s.height = d.height;
        s.refreshHz = d.refreshHz > 0U ? d.refreshHz : 60U;
        s.hdr10 = d.hdr10;
        s.primary = d.primary;
        if (const DisplaySourceState* prev = findDisplay(d.id)) {
            s.attachCount = prev->attachCount;
        }
        next.push_back(std::move(s));
    }

    for (const DisplaySourceState& prev : displays_) {
        if (prev.kind != DisplaySourceKind::Virtual) continue;
        if (prev.attachCount == 0U && prev.virtualLeaseId == 0U) continue;
        if (next.size() >= MAX_DISPLAY_SOURCES) break;
        next.push_back(prev);
    }

    displays_ = std::move(next);
}

void StreamRegistry::bindVirtualDisplayLease(const std::string& sourceId, uint64_t leaseId,
                                             uint32_t width, uint32_t height, uint32_t refreshHz,
                                             bool hdr10) {
    if (DisplaySourceState* disp = findDisplayMut(sourceId)) {
        disp->virtualLeaseId = leaseId;
        if (width > 0U) disp->width = width;
        if (height > 0U) disp->height = height;
        if (refreshHz > 0U) disp->refreshHz = refreshHz;
        disp->hdr10 = hdr10;
        return;
    }
    if (displays_.size() >= MAX_DISPLAY_SOURCES) return;
    DisplaySourceState s;
    s.sourceId = sourceId;
    s.displayKey = displayKeyFromId(sourceId);
    s.kind = DisplaySourceKind::Virtual;
    s.label = "Virtual Display " + std::to_string(activeVirtualDisplayCount() + 1U);
    s.friendlyName = s.label;
    s.width = width > 0U ? width : 1920U;
    s.height = height > 0U ? height : 1080U;
    s.refreshHz = refreshHz > 0U ? refreshHz : 60U;
    s.hdr10 = hdr10;
    s.virtualLeaseId = leaseId;
    displays_.push_back(std::move(s));
}

void StreamRegistry::markVirtualDisplayFirstFrame(const std::string& sourceId) noexcept {
    if (DisplaySourceState* disp = findDisplayMut(sourceId)) { disp->deliveredFirstFrame = true; }
}

StreamInputPolicy StreamRegistry::defaultInputPolicyFor(DeviceRole role) const noexcept {
    if (role == DeviceRole::Admin) {
        return StreamInputPolicy::fromMode(InputControlMode::Interactive);
    }
    if (panicMutedGuests_) { return StreamInputPolicy::fromMode(InputControlMode::ViewOnly); }
    return StreamInputPolicy::fromMode(config_.autoApproveGuestGamepad
                                           ? InputControlMode::GamepadOnly
                                           : InputControlMode::ViewOnly);
}

CreateStreamOutcome StreamRegistry::createStream(DeviceRef caller, std::string_view callerDeviceId,
                                                 std::string_view callerDeviceName,
                                                 DeviceRole callerRole,
                                                 const CreateStreamRequest& req,
                                                 uint32_t freshStreamId, uint64_t nowUs) {
    CreateStreamOutcome out;
    if (freshStreamId == 0U) {
        out.error = RegistryError::InvalidRequest;
        return out;
    }
    if (req.takeOver && callerRole != DeviceRole::Admin) {
        out.error = RegistryError::TakeoverRequiresAdmin;
        return out;
    }
    if (streams_.size() >= MAX_ACTIVE_STREAMS && !req.takeOver) {
        out.error = RegistryError::StreamLimitReached;
        return out;
    }
    if (req.transport == StreamTransport::CastWebRtc &&
        activeCastStreamCount() >= MAX_CAST_LANES_V8) {
        out.error = RegistryError::CastLimitReached;
        return out;
    }

    const bool wantsVideo = req.displayMode != DisplayRequestMode::None;
    const bool wantsAudio =
        req.audioRoute != AudioRouteMode::Off && req.audioRoute != AudioRouteMode::PcOnly;
    if (!wantsVideo && !wantsAudio) {
        out.error = RegistryError::NothingPlayable;
        return out;
    }
    if (req.transport == StreamTransport::NativeUdp && !req.viewer.has_value()) {
        out.error = RegistryError::ViewerNeeded;
        return out;
    }

    // Resolve stream parameters when native viewer descriptor is supplied.
    StreamParams pickedParams{};
    if (req.viewer.has_value()) {
        const bool virtActive = (req.displayMode == DisplayRequestMode::CreateVirtual);
        const std::optional<StreamParams> chosen =
            resolveStreamParams(hostScreen_, *req.viewer, hostSoundAvailable_, wantsVideo,
                                wantsAudio, req.quickSettings, virtActive);
        if (!chosen || (wantsVideo && !chosen->video.has_value()) ||
            (!wantsVideo && wantsAudio && chosen->audioChannels == 0U)) {
            out.error = RegistryError::NothingPlayable;
            return out;
        }
        pickedParams = *chosen;
    }

    // Resolve target display source (Topology A attach vs Topology B virtual create).
    std::string chosenSourceId;
    DisplaySourceKind chosenKind = DisplaySourceKind::Physical;
    bool needsVirtualCreate = false;

    if (wantsVideo) {
        if (req.displayMode == DisplayRequestMode::CreateVirtual) {
            if (!config_.virtualDisplayDriverAvailable) {
                out.error = RegistryError::VirtualDisplayDriverUnavailable;
                out.fallbackAttachDisplayId = primaryPhysicalDisplayId();
                return out;
            }
            const std::string virtId = virtualSourceIdFor(callerDeviceId, freshStreamId);
            if (const DisplaySourceState* existingVirt = findDisplay(virtId)) {
                chosenSourceId = existingVirt->sourceId;
                chosenKind = DisplaySourceKind::Virtual;
            } else {
                if (activeVirtualDisplayCount() >= config_.maxVirtualDisplays ||
                    displays_.size() >= MAX_DISPLAY_SOURCES) {
                    out.error = RegistryError::VirtualDisplayLimitReached;
                    out.maxVirtualDisplays = config_.maxVirtualDisplays;
                    out.fallbackAttachDisplayId = primaryPhysicalDisplayId();
                    return out;
                }
                chosenSourceId = virtId;
                chosenKind = DisplaySourceKind::Virtual;
                needsVirtualCreate = true;
            }
        } else if (req.displayMode == DisplayRequestMode::Attach && !req.targetDisplayId.empty()) {
            const DisplaySourceState* disp = findDisplay(req.targetDisplayId);
            if (disp == nullptr) {
                out.error = RegistryError::UnknownDisplay;
                return out;
            }
            chosenSourceId = disp->sourceId;
            chosenKind = disp->kind;
        } else {
            // Auto: pick explicit target if present, else primary physical display,
            // else first active display, else synthetic "primary".
            if (!req.targetDisplayId.empty()) {
                if (const DisplaySourceState* disp = findDisplay(req.targetDisplayId)) {
                    chosenSourceId = disp->sourceId;
                    chosenKind = disp->kind;
                }
            }
            if (chosenSourceId.empty()) {
                chosenSourceId = primaryPhysicalDisplayId();
                if (const DisplaySourceState* disp = findDisplay(chosenSourceId)) {
                    chosenKind = disp->kind;
                } else {
                    chosenSourceId = "primary";
                    chosenKind = DisplaySourceKind::Physical;
                }
            }
        }
    }

    // Admin takeover evicts sibling native streams cleanly (preserving Cast unless targeted).
    if (req.takeOver) {
        std::vector<uint32_t> toEvict;
        for (const StreamEntry& s : streams_) {
            if (s.ownerDevice != caller && s.transport == StreamTransport::NativeUdp) {
                toEvict.push_back(s.streamId);
            }
        }
        for (const uint32_t sid : toEvict) {
            (void)deleteStream(caller, DeviceRole::Admin, sid, EndReason::TakenOver);
            out.evictedStreams.push_back(sid);
        }
    }

    // Ensure display source row exists and increment refcount.
    if (wantsVideo) {
        DisplaySourceState* disp = findDisplayMut(chosenSourceId);
        if (disp == nullptr) {
            DisplaySourceState created;
            created.sourceId = chosenSourceId;
            created.displayKey = displayKeyFromId(chosenSourceId);
            created.kind = chosenKind;
            created.label =
                chosenKind == DisplaySourceKind::Virtual
                    ? ("Virtual Display " + std::to_string(activeVirtualDisplayCount() + 1U))
                    : ("Display " + std::to_string(displays_.size() + 1U));
            created.friendlyName = created.label;
            created.width = chosenKind == DisplaySourceKind::Virtual
                                ? req.virtualWidth
                                : (hostScreen_.width > 0U ? hostScreen_.width : 1920U);
            created.height = chosenKind == DisplaySourceKind::Virtual
                                 ? req.virtualHeight
                                 : (hostScreen_.height > 0U ? hostScreen_.height : 1080U);
            created.refreshHz = chosenKind == DisplaySourceKind::Virtual
                                    ? req.virtualRefreshHz
                                    : (hostScreen_.refreshHz > 0U ? hostScreen_.refreshHz : 60U);
            created.hdr10 = chosenKind == DisplaySourceKind::Virtual ? req.virtualHdr10 : false;
            created.primary = displays_.empty() && chosenKind == DisplaySourceKind::Physical;
            displays_.push_back(std::move(created));
            disp = &displays_.back();
        }
        ++disp->attachCount;
    }

    // Apply least-privilege input policy: Guests can never self-elevate above their
    // configured default, and panic-mute forces all Guests to ViewOnly.
    StreamInputPolicy policy = defaultInputPolicyFor(callerRole);
    if (req.requestedInputMode.has_value()) {
        if (callerRole == DeviceRole::Admin ||
            inputModeRankAtMost(*req.requestedInputMode, policy.mode)) {
            policy = StreamInputPolicy::fromMode(*req.requestedInputMode);
        }
    }
    if (req.transport == StreamTransport::CastWebRtc) {
        policy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
    }

    StreamEntry entry;
    entry.streamId = freshStreamId;
    entry.ownerDevice = caller;
    entry.ownerDeviceId = std::string(callerDeviceId);
    entry.ownerDeviceName = std::string(callerDeviceName);
    entry.ownerRole = callerRole;
    entry.transport = req.transport;
    entry.state =
        needsVirtualCreate ? StreamLifecycleState::AllocatingDisplay : StreamLifecycleState::Live;
    entry.displaySourceId = chosenSourceId;
    entry.displayKey = chosenSourceId.empty() ? 0U : displayKeyFromId(chosenSourceId);
    entry.displayKind = chosenKind;
    entry.hasVideo = wantsVideo;
    entry.hasAudio = wantsAudio;
    entry.castRef = req.castRef;
    entry.inputPolicy = policy;
    entry.prePanicMode = policy.mode;
    entry.audioRoute = req.audioRoute;
    entry.audioSource = req.audioSource;
    entry.audioTargetPid = req.audioTargetPid;
    entry.soundStrategy = req.soundStrategy;
    entry.audioChannels = pickedParams.audioChannels > 0U ? pickedParams.audioChannels : 2U;
    entry.app = req.app;
    entry.params = pickedParams;
    if (req.viewer) entry.baseViewer = *req.viewer;
    entry.quickSettings = req.quickSettings;
    if (pickedParams.video) {
        entry.encodeKey = makeProfileKey(entry.displayKey, *pickedParams.video, req.quickSettings);
    }
    entry.createdAtUs = nowUs;
    streams_.push_back(std::move(entry));

    touchEpoch();
    out.error = RegistryError::None;
    out.streamId = freshStreamId;
    out.displaySourceId = chosenSourceId;
    out.needsVirtualDisplayCreate = needsVirtualCreate;
    return out;
}

CreateStreamOutcome StreamRegistry::upsertLegacyStream(DeviceRef caller,
                                                       std::string_view callerDeviceId,
                                                       std::string_view callerDeviceName,
                                                       DeviceRole callerRole, const ScreenPut& put,
                                                       bool takeOver, uint32_t freshStreamId,
                                                       uint64_t nowUs) {
    // Check if caller already owns a live native stream: update/stop strictly that
    // stream without evicting sibling viewers!
    const StreamEntry* existing = findDevicePrimaryStream(caller);

    const bool stopVideo = put.video.has_value() && *put.video == PictureTarget::None;
    const bool stopAudio = put.audio.has_value() && *put.audio == SoundTarget::None;

    if (existing != nullptr) {
        const uint32_t existingId = existing->streamId;
        const bool nextVideo =
            put.video.has_value() ? (*put.video == PictureTarget::Self) : existing->hasVideo;
        const AudioRouteMode nextRoute =
            put.audio.has_value() ? audioRouteFromLegacy(*put.audio) : existing->audioRoute;
        const bool nextAudio =
            nextRoute != AudioRouteMode::Off && nextRoute != AudioRouteMode::PcOnly;

        if (!nextVideo && !nextAudio) {
            (void)deleteStream(caller, callerRole, existingId, EndReason::Stopped);
            CreateStreamOutcome out;
            out.error = RegistryError::None;
            out.streamId = 0U;
            return out;
        }

        // Preserve Sound-Alone on the same streamId when stopping video while audio stays Self!
        PatchStreamRequest patch;
        if (stopVideo) patch.displayMode = DisplayRequestMode::None;
        if (put.audio.has_value()) patch.audioRoute = nextRoute;
        if (put.quickSettings.has_value()) patch.quickSettings = *put.quickSettings;
        const PatchStreamOutcome patched = patchStream(caller, callerRole, existingId, patch);
        CreateStreamOutcome out;
        out.error = patched.error;
        out.streamId = existingId;
        if (const StreamEntry* updated = findStream(existingId)) {
            out.displaySourceId = updated->displaySourceId;
        }
        return out;
    }

    // No existing stream for caller; if they asked to stop everything, no-op cleanly.
    if ((stopVideo || !put.video.has_value()) && (stopAudio || !put.audio.has_value())) {
        CreateStreamOutcome out;
        out.error = RegistryError::None;
        return out;
    }

    CreateStreamRequest req;
    req.transport = (put.video && *put.video == PictureTarget::Cast) ? StreamTransport::CastWebRtc
                                                                     : StreamTransport::NativeUdp;
    req.castRef = put.cast;
    req.takeOver = takeOver;
    req.app = put.app;
    req.viewer = put.viewer;
    if (put.quickSettings) req.quickSettings = *put.quickSettings;
    if (!put.video.has_value() || *put.video == PictureTarget::None) {
        req.displayMode = DisplayRequestMode::None;
    } else if (put.quickSettings &&
               put.quickSettings->displayStrategy == DisplayStrategyPreference::Virtual) {
        req.displayMode = DisplayRequestMode::CreateVirtual;
        if (put.viewer) {
            if (put.viewer->displayWidth > 0U) req.virtualWidth = put.viewer->displayWidth;
            if (put.viewer->displayHeight > 0U) req.virtualHeight = put.viewer->displayHeight;
            if (put.viewer->displayRefreshHz > 0U) {
                req.virtualRefreshHz = put.viewer->displayRefreshHz;
            }
            req.virtualHdr10 = put.viewer->displayHdr10;
        }
    } else {
        req.displayMode = DisplayRequestMode::Auto;
    }
    req.audioRoute = put.audio.has_value() ? audioRouteFromLegacy(*put.audio)
                                           : (req.displayMode == DisplayRequestMode::None
                                                  ? AudioRouteMode::Off
                                                  : AudioRouteMode::WithStream);
    return createStream(caller, callerDeviceId, callerDeviceName, callerRole, req, freshStreamId,
                        nowUs);
}

PatchStreamOutcome StreamRegistry::patchStream(DeviceRef caller, DeviceRole callerRole,
                                               uint32_t streamId, const PatchStreamRequest& patch) {
    PatchStreamOutcome out;
    auto it = std::find_if(streams_.begin(), streams_.end(),
                           [streamId](const StreamEntry& s) { return s.streamId == streamId; });
    if (it == streams_.end()) {
        out.error = RegistryError::UnknownStream;
        return out;
    }
    if (it->ownerDevice != caller && callerRole != DeviceRole::Admin) {
        out.error = RegistryError::Forbidden;
        return out;
    }

    uint8_t fastPath = 1U;
    bool structuralChange = false;

    if (patch.audioRoute.has_value()) {
        it->audioRoute = *patch.audioRoute;
        it->hasAudio = (*patch.audioRoute != AudioRouteMode::Off &&
                        *patch.audioRoute != AudioRouteMode::PcOnly);
    }
    if (patch.audioSource.has_value()) it->audioSource = *patch.audioSource;
    if (patch.audioTargetPid.has_value()) it->audioTargetPid = *patch.audioTargetPid;
    if (patch.soundStrategy.has_value()) it->soundStrategy = *patch.soundStrategy;

    if (patch.displayMode.has_value() && *patch.displayMode == DisplayRequestMode::None &&
        it->hasVideo) {
        // Detach video cleanly while preserving Sound-Alone on the same streamId.
        const std::string prevDispId = it->displaySourceId;
        it->hasVideo = false;
        it->displaySourceId.clear();
        it->displayKey = 0U;
        it->params.video.reset();
        out.displayChanged = true;
        out.detachedDisplayId = prevDispId;
        if (DisplaySourceState* prevDisp = findDisplayMut(prevDispId)) {
            if (prevDisp->attachCount > 0U) --prevDisp->attachCount;
            if (prevDisp->kind == DisplaySourceKind::Virtual && prevDisp->attachCount == 0U &&
                prevDisp->virtualLeaseId != 0U) {
                out.releaseDetachedVirtualDisplay = true;
                out.releasedVirtualLeaseId = prevDisp->virtualLeaseId;
                prevDisp->virtualLeaseId = 0U;
                prevDisp->deliveredFirstFrame = false;
            }
        }
        fastPath = 2U;
        structuralChange = true;
    } else if (patch.targetDisplayId.has_value() && !patch.targetDisplayId->empty() &&
               *patch.targetDisplayId != it->displaySourceId) {
        DisplaySourceState* nextDisp = findDisplayMut(*patch.targetDisplayId);
        if (nextDisp == nullptr) {
            out.error = RegistryError::UnknownDisplay;
            return out;
        }
        const std::string prevDispId = it->displaySourceId;
        if (DisplaySourceState* prevDisp = findDisplayMut(prevDispId)) {
            if (prevDisp->attachCount > 0U) --prevDisp->attachCount;
            if (prevDisp->kind == DisplaySourceKind::Virtual && prevDisp->attachCount == 0U &&
                prevDisp->virtualLeaseId != 0U) {
                out.releaseDetachedVirtualDisplay = true;
                out.releasedVirtualLeaseId = prevDisp->virtualLeaseId;
                prevDisp->virtualLeaseId = 0U;
                prevDisp->deliveredFirstFrame = false;
            }
        }
        ++nextDisp->attachCount;
        it->hasVideo = true;
        it->displaySourceId = nextDisp->sourceId;
        it->displayKey = nextDisp->displayKey;
        it->displayKind = nextDisp->kind;
        out.displayChanged = true;
        out.detachedDisplayId = prevDispId;
        fastPath = 2U;
        structuralChange = true;
    }

    if (patch.quickSettings.has_value()) {
        const QuickSettings& qs = *patch.quickSettings;
        const bool codecChanged = qs.codec.has_value() && qs.codec != it->quickSettings.codec;
        if (qs.targetWidth) it->quickSettings.targetWidth = qs.targetWidth;
        if (qs.targetHeight) it->quickSettings.targetHeight = qs.targetHeight;
        if (qs.maxWidth) it->quickSettings.maxWidth = qs.maxWidth;
        if (qs.maxHeight) it->quickSettings.maxHeight = qs.maxHeight;
        if (qs.maxFps) it->quickSettings.maxFps = qs.maxFps;
        if (qs.maxBitrateKbps) it->quickSettings.maxBitrateKbps = qs.maxBitrateKbps;
        if (qs.hdr) it->quickSettings.hdr = qs.hdr;
        if (qs.codec) it->quickSettings.codec = qs.codec;
        if (qs.chroma) it->quickSettings.chroma = qs.chroma;
        if (qs.audioChannels) it->quickSettings.audioChannels = qs.audioChannels;
        if (qs.pacingMode) it->quickSettings.pacingMode = qs.pacingMode;
        if (qs.displayStrategy) it->quickSettings.displayStrategy = qs.displayStrategy;
        if (qs.soundStrategy) it->quickSettings.soundStrategy = qs.soundStrategy;

        if (!isRateTuningOnly(qs)) {
            fastPath = std::max<uint8_t>(
                fastPath, (codecChanged && !it->baseViewer.liveCodecSwitch) ? 3U : 2U);
            structuralChange = true;
        }

        if (it->transport == StreamTransport::NativeUdp && it->baseViewer.videoCount > 0U) {
            if (const std::optional<StreamParams> recomputed = resolveStreamParams(
                    hostScreen_, it->baseViewer, hostSoundAvailable_, it->hasVideo, it->hasAudio,
                    it->quickSettings, it->displayKind == DisplaySourceKind::Virtual)) {
                it->params = *recomputed;
                if (it->params.audioChannels > 0U) it->audioChannels = it->params.audioChannels;
                if (it->params.video) {
                    it->encodeKey =
                        makeProfileKey(it->displayKey, *it->params.video, it->quickSettings);
                }
            }
        }
    }

    if (structuralChange) touchEpoch();
    out.error = RegistryError::None;
    out.fastPath = fastPath;
    return out;
}

DeleteStreamOutcome StreamRegistry::deleteStream(DeviceRef caller, DeviceRole callerRole,
                                                 uint32_t streamId, EndReason reason) {
    DeleteStreamOutcome out;
    auto it = std::find_if(streams_.begin(), streams_.end(),
                           [streamId](const StreamEntry& s) { return s.streamId == streamId; });
    if (it == streams_.end()) {
        out.error = RegistryError::UnknownStream;
        return out;
    }
    if (caller != 0U && it->ownerDevice != caller && callerRole != DeviceRole::Admin) {
        out.error = RegistryError::Forbidden;
        return out;
    }

    out.existed = true;
    out.transport = it->transport;
    out.detachedDisplayId = it->displaySourceId;

    if (it->hasVideo && !it->displaySourceId.empty()) {
        if (DisplaySourceState* disp = findDisplayMut(it->displaySourceId)) {
            if (disp->attachCount > 0U) --disp->attachCount;
            if (disp->kind == DisplaySourceKind::Virtual && disp->attachCount == 0U) {
                out.releaseVirtualDisplay = true;
                out.releasedVirtualLeaseId = disp->virtualLeaseId;
                disp->virtualLeaseId = 0U;
                disp->deliveredFirstFrame = false;
            }
        }
    }

    recordEnded(*it, reason);
    streams_.erase(it);
    touchEpoch();
    out.error = RegistryError::None;
    return out;
}

CreateStreamOutcome StreamRegistry::registerExternalPeer(
    uint32_t streamId, std::string_view clientId, std::string_view clientName,
    const std::string& targetDisplayId, const VideoParams& video, bool withAudio, uint64_t nowUs) {
    CreateStreamOutcome out;
    if (streamId == 0U || streams_.size() >= MAX_ACTIVE_STREAMS) {
        out.error = streams_.size() >= MAX_ACTIVE_STREAMS ? RegistryError::StreamLimitReached
                                                          : RegistryError::InvalidRequest;
        return out;
    }

    std::string chosenSourceId = targetDisplayId;
    if (chosenSourceId.empty() || findDisplay(chosenSourceId) == nullptr) {
        chosenSourceId = primaryPhysicalDisplayId();
        if (chosenSourceId.empty()) chosenSourceId = "primary";
    }
    DisplaySourceState* disp = findDisplayMut(chosenSourceId);
    if (disp == nullptr && displays_.size() < MAX_DISPLAY_SOURCES) {
        DisplaySourceState created;
        created.sourceId = chosenSourceId;
        created.displayKey = displayKeyFromId(chosenSourceId);
        created.kind = DisplaySourceKind::Physical;
        created.label = "Display 1";
        created.friendlyName = "Display 1";
        created.width = video.width > 0U ? video.width : 1920U;
        created.height = video.height > 0U ? video.height : 1080U;
        created.refreshHz = video.fps > 0U ? video.fps : 60U;
        created.primary = displays_.empty();
        displays_.push_back(std::move(created));
        disp = &displays_.back();
    }
    if (disp != nullptr) ++disp->attachCount;

    StreamEntry entry;
    entry.streamId = streamId;
    entry.ownerDevice = 0U;
    entry.ownerDeviceId = std::string(clientId);
    entry.ownerDeviceName = std::string(clientName);
    entry.ownerRole = DeviceRole::Admin;
    entry.transport = StreamTransport::GameStream;
    entry.state = StreamLifecycleState::Live;
    entry.displaySourceId = chosenSourceId;
    entry.displayKey = displayKeyFromId(chosenSourceId);
    entry.displayKind = disp ? disp->kind : DisplaySourceKind::Physical;
    entry.hasVideo = true;
    entry.hasAudio = withAudio;
    entry.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::Interactive);
    entry.prePanicMode = InputControlMode::Interactive;
    entry.audioRoute = withAudio ? AudioRouteMode::WithStream : AudioRouteMode::Off;
    entry.params.video = video;
    entry.encodeKey = makeProfileKey(entry.displayKey, video, {});
    entry.createdAtUs = nowUs;
    streams_.push_back(std::move(entry));

    touchEpoch();
    out.error = RegistryError::None;
    out.streamId = streamId;
    out.displaySourceId = chosenSourceId;
    return out;
}

DeleteStreamOutcome StreamRegistry::unregisterExternalPeer(uint32_t streamId, EndReason reason) {
    return deleteStream(0U, DeviceRole::Admin, streamId, reason);
}

std::vector<DeleteStreamOutcome>
StreamRegistry::endDeviceStreams(DeviceRef device, EndReason reason, bool includeCast) {
    std::vector<uint32_t> ids;
    for (const StreamEntry& s : streams_) {
        if (s.ownerDevice != device) continue;
        if (!includeCast && s.transport == StreamTransport::CastWebRtc) continue;
        ids.push_back(s.streamId);
    }
    std::vector<DeleteStreamOutcome> results;
    results.reserve(ids.size());
    for (const uint32_t sid : ids) {
        results.push_back(deleteStream(0U, DeviceRole::Admin, sid, reason));
    }
    return results;
}

RegistryError StreamRegistry::setInputPolicy(DeviceRef caller, DeviceRole callerRole,
                                             uint32_t streamId, InputControlMode requestedMode) {
    auto it = std::find_if(streams_.begin(), streams_.end(),
                           [streamId](const StreamEntry& s) { return s.streamId == streamId; });
    if (it == streams_.end()) return RegistryError::UnknownStream;
    if (callerRole != DeviceRole::Admin) {
        if (it->ownerDevice != caller) return RegistryError::Forbidden;
        // Guests may self-downgrade, never self-escalate.
        if (!inputModeRankAtMost(requestedMode, it->inputPolicy.mode)) {
            return RegistryError::Forbidden;
        }
    }
    if (panicMutedGuests_ && it->ownerRole == DeviceRole::Guest &&
        requestedMode != InputControlMode::ViewOnly) {
        return RegistryError::Forbidden;
    }
    it->inputPolicy = StreamInputPolicy::fromMode(requestedMode);
    it->prePanicMode = requestedMode;
    touchEpoch();
    return RegistryError::None;
}

RegistryError StreamRegistry::setPanicMuteGuests(DeviceRole callerRole, bool muted) {
    if (callerRole != DeviceRole::Admin) return RegistryError::Forbidden;
    if (panicMutedGuests_ == muted) return RegistryError::None;
    panicMutedGuests_ = muted;
    for (StreamEntry& s : streams_) {
        if (s.ownerRole != DeviceRole::Guest) continue;
        if (muted) {
            s.prePanicMode = s.inputPolicy.mode;
            s.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
        } else {
            s.inputPolicy = StreamInputPolicy::fromMode(s.prePanicMode);
        }
    }
    touchEpoch();
    return RegistryError::None;
}

bool StreamRegistry::shouldBlankPhysicalMonitors() const noexcept {
    bool anyVideo = false;
    bool anyVirtualDelivered = false;
    for (const StreamEntry& s : streams_) {
        if (!s.hasVideo) continue;
        anyVideo = true;
        if (s.displayKind == DisplaySourceKind::Physical) return false;
        if (const DisplaySourceState* disp = findDisplay(s.displaySourceId)) {
            if (disp->kind == DisplaySourceKind::Virtual && disp->deliveredFirstFrame) {
                anyVirtualDelivered = true;
            }
        }
    }
    return anyVideo && anyVirtualDelivered;
}

bool StreamRegistry::shouldMuteHostSpeakers() const noexcept {
    bool anyAudio = false;
    for (const StreamEntry& s : streams_) {
        if (s.audioRoute == AudioRouteMode::PcOnly || s.audioRoute == AudioRouteMode::Both) {
            return false;
        }
        if (s.hasAudio) anyAudio = true;
    }
    return anyAudio;
}

bool StreamRegistry::hasAnyActiveAudioStream() const noexcept {
    return std::any_of(streams_.begin(), streams_.end(),
                       [](const StreamEntry& s) { return s.hasAudio; });
}

bool StreamRegistry::canResetDisplayMode(const std::string& sourceId) const noexcept {
    const DisplaySourceState* disp = findDisplay(sourceId);
    return disp == nullptr || disp->attachCount == 0U;
}

uint32_t StreamRegistry::activeVirtualDisplayCount() const noexcept {
    uint32_t count = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0U)) {
            ++count;
        }
    }
    return count;
}

uint32_t StreamRegistry::activeCastStreamCount() const noexcept {
    uint32_t count = 0U;
    for (const StreamEntry& s : streams_) {
        if (s.transport == StreamTransport::CastWebRtc) ++count;
    }
    return count;
}

const StreamEntry* StreamRegistry::findStream(uint32_t streamId) const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.streamId == streamId) return &s;
    }
    return nullptr;
}

const StreamEntry* StreamRegistry::findDevicePrimaryStream(DeviceRef device) const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.ownerDevice == device && s.transport == StreamTransport::NativeUdp) return &s;
    }
    return nullptr;
}

const DisplaySourceState* StreamRegistry::findDisplay(const std::string& sourceId) const noexcept {
    for (const DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) return &d;
    }
    return nullptr;
}

DisplaySourceState* StreamRegistry::findDisplayMut(const std::string& sourceId) noexcept {
    for (DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) return &d;
    }
    return nullptr;
}

std::string StreamRegistry::primaryPhysicalDisplayId() const {
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical && d.primary) return d.sourceId;
    }
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical) return d.sourceId;
    }
    return {};
}

void StreamRegistry::recordEnded(const StreamEntry& entry, EndReason reason) {
    EndedStreamRecord rec;
    rec.streamId = entry.streamId;
    rec.ownerDevice = entry.ownerDevice;
    rec.reason = reason;
    rec.what = entry.hasVideo ? EndedWhat::Picture : EndedWhat::Sound;
    rec.app = entry.app;
    rec.epoch = epoch_.current();
    if (ended_.size() >= MAX_ENDED_RECORDS) ended_.erase(ended_.begin());
    ended_.push_back(rec);
}

void StreamRegistry::touchEpoch() noexcept { epoch_.move(); }

StreamRegistrySnapshot StreamRegistry::snapshotFor(DeviceRef caller, DeviceRole callerRole) const {
    StreamRegistrySnapshot snap;
    snap.epoch = epoch_.current();
    snap.panicMutedGuests = panicMutedGuests_;
    snap.maxVirtualDisplays = config_.maxVirtualDisplays;
    snap.activeVirtualDisplays = activeVirtualDisplayCount();

    snap.displays.reserve(displays_.size());
    for (DisplaySourceState d : displays_) {
        if (callerRole != DeviceRole::Admin) {
            // Privacy isolation (D-66): scrub friendly hardware names for Guests.
            d.friendlyName = d.label;
        }
        snap.displays.push_back(std::move(d));
    }

    for (const StreamEntry& s : streams_) {
        if (callerRole == DeviceRole::Admin || s.ownerDevice == caller) {
            snap.streams.push_back(s);
        }
    }
    return snap;
}

StreamRegistrySnapshot StreamRegistry::adminSnapshot() const {
    return snapshotFor(0U, DeviceRole::Admin);
}

std::optional<StreamParams> resolveStreamParams(const HostScreen& host,
                                                const ViewerDescriptor& baseViewer,
                                                bool hostSoundAvailable, bool wantsVideo,
                                                bool wantsAudio, const QuickSettings& qs,
                                                bool virtualDisplayActive) noexcept {
    const ViewerDescriptor effective = applyQuickSettings(baseViewer, qs, virtualDisplayActive);
    StreamParams out;
    out.cipher = pickCipher(effective, host);
    out.reportEveryFrames = pickReportEveryFrames(effective.link);
    out.viewerPort = effective.port;
    if (wantsVideo) {
        out.video = pickVideo(effective, host);
        if (!out.video.has_value()) return std::nullopt;
    }
    if (wantsAudio && hostSoundAvailable) { out.audioChannels = pickAudioChannels(effective); }
    if (!out.video.has_value() && out.audioChannels == 0U) return std::nullopt;
    return out;
}

} // namespace satellite::screen
