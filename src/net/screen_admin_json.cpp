// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin/dashboard & diagnostics screen JSON serializers (overview, self-check,
// debug counters).
#include "net/screen_json_internal.h"

#include <algorithm>

namespace satellite::screen {

namespace {

JsonOut spotJson(const ScreenOverview::Spot& spot) {
    JsonOut j;
    switch (spot.on) {
    case Place::Kind::None:
        j["on"] = "none";
        return j;
    case Place::Kind::Device:
        j["on"] = "device";
        break;
    case Place::Kind::Cast:
        j["on"] = "cast";
        break;
    }
    j["name"] = spot.name;
    j["deviceId"] = spot.deviceId;
    return j;
}

JsonOut lookedForJson(const std::vector<ShownApp>& listed) {
    JsonOut j = JsonOut::array();
    for (const LookedForApp& app : LOOKED_FOR_APPS) {
        JsonOut entry;
        entry["kind"] = app.kind;
        entry["name"] = app.name;
        entry["found"] = std::any_of(listed.begin(), listed.end(), [&app](const ShownApp& shown) {
            return shown.app.kind == app.kind;
        });
        j.push_back(std::move(entry));
    }
    return j;
}

JsonOut strategyOptionJson(const StrategyOptionStatus& opt) {
    JsonOut j;
    j["id"] = opt.id != nullptr ? opt.id : "";
    j["supported"] = opt.supported;
    j["available"] = opt.available;
    if (opt.reason == StrategyReason::None) {
        j["reason"] = nullptr;
    } else {
        j["reason"] = strategyReasonName(opt.reason);
    }
    return j;
}

JsonOut ownerDisplayJson(const DisplayDescriptor& display, size_t index) {
    JsonOut j;
    j["id"] = display.id;
    j["label"] = display.label.empty() ? ("Display " + std::to_string(index + 1)) : display.label;
    j["friendlyName"] =
        display.friendlyName.empty() ? j["label"].get<std::string>() : display.friendlyName;
    j["width"] = display.width;
    j["height"] = display.height;
    j["refreshHz"] = display.refreshHz;
    j["hdr10"] = display.hdr10;
    j["primary"] = display.primary;
    j["virtual"] = display.isVirtual;
    return j;
}

template <typename Number>
void putKnown(JsonOut& into, const char* key, const std::optional<Number>& figure) {
    if (figure) into[key] = *figure;
}

JsonOut castFiguresJson(const cast::StreamFigures& figures) {
    JsonOut j = JsonOut::object();
    putKnown(j, "framesPerSecond", figures.framesPerSecond);
    putKnown(j, "decodeMs", figures.decodeMs);
    putKnown(j, "bufferMs", figures.bufferMs);
    putKnown(j, "roundTripMs", figures.roundTripMs);
    putKnown(j, "framesDropped", figures.framesDropped);
    putKnown(j, "framesDecoded", figures.framesDecoded);
    putKnown(j, "width", figures.width);
    putKnown(j, "height", figures.height);
    return j;
}

JsonOut castPictureJson(const CastPicture& picture) {
    JsonOut j;
    j["state"] = detail::standingName(picture.standing);
    if (picture.display) {
        j["display"]["width"] = picture.display->width;
        j["display"]["height"] = picture.display->height;
        if (picture.display->maxRefreshRateHz > 0U) {
            j["display"]["maxRefreshRateHz"] = picture.display->maxRefreshRateHz;
        }
        JsonOut hdrFormats = JsonOut::array();
        if (picture.display->hdr10) hdrFormats.push_back("hdr10");
        if (picture.display->hlg) hdrFormats.push_back("hlg");
        if (picture.display->dv) hdrFormats.push_back("dv");
        if (!hdrFormats.empty()) j["display"]["hdrFormats"] = std::move(hdrFormats);
    }
    JsonOut figures = castFiguresJson(picture.figures);
    if (picture.sender) {
        const CastSenderFigures& s = *picture.sender;
        figures["bitsPerSecond"] = s.bitsPerSecond;
        figures["sentBitsPerSecond"] = s.sentBitsPerSecond;
        figures["roundTripUs"] = s.roundTripUs;
        if (s.lossPerMillion) figures["lossPerMillion"] = *s.lossPerMillion;
        figures["framesSent"] = s.framesSent;
        figures["bytesSent"] = s.bytesSent;
        figures["captureUs"] = s.captureUs;
        figures["encodeUs"] = s.encodeUs;
        figures["hostQueueUs"] = s.hostQueueUs;
        figures["hdr10"] = s.hdr10;
        figures["sentFps"] = s.sentFps;
        figures["orderedFps"] = s.orderedFps;
        figures["behind"] = s.behind;
    }
    j["figures"] = std::move(figures);
    return j;
}

JsonOut castInUseJson(const CastDevice& device, const CastPicture& picture) {
    JsonOut j;
    j["id"] = device.target;
    j["kind"] = "cast";
    j["name"] = device.name;
    j["model"] = device.model;
    j.update(castPictureJson(picture));
    if (!picture.figures.codec.empty()) j["figures"]["codec"] = picture.figures.codec;
    return j;
}

JsonOut castEndedJson(const ScreenOverview::CastFailure& failure) {
    JsonOut j;
    j["reason"] = endReasonName(failure.reason);
    j["cause"] = detail::troubleName(failure.trouble);
    return j;
}

JsonOut namedCastEndedJson(const ScreenOverview::CastFailure& failure) {
    JsonOut j;
    j["name"] = failure.name;
    j.update(castEndedJson(failure));
    j["detail"] = failure.why;
    return j;
}

JsonOut streamFiguresJson(const ScreenOverview::Viewer& viewer) {
    JsonOut j;
    j["opened"] = viewer.opened;
    j["aead"] = detail::cipherName(viewer.params.cipher);
    if (viewer.params.video) {
        j["video"] = detail::videoJson(*viewer.params.video);
        j["hdr"] = hdrDynamicRangeName(viewer.params.video->hdr10);
        j["displayMode"] = displayStrategyName(viewer.params.video->displayMode);
    }
    if (viewer.params.audioChannels != 0) {
        j["audio"] = detail::audioJson(viewer.params.audioChannels, viewer.soundStrategyActive);
    }
    j["strategyActive"] = displayStrategyName(viewer.strategyActive);
    j["soundStrategyActive"] = soundStrategyName(viewer.soundStrategyActive);
    j["bitsPerSecond"] = viewer.bitsPerSecond;
    j["roundTripUs"] = viewer.roundTripUs;
    if (viewer.lossPerMillion) j["lossPerMillion"] = *viewer.lossPerMillion;
    j["framesSent"] = viewer.framesSent;
    j["bytesSent"] = viewer.bytesSent;
    j["captureUs"] = viewer.captureUs;
    j["encodeUs"] = viewer.encodeUs;
    j["hostQueueUs"] = viewer.hostQueueUs;
    j["clientDecodeUs"] = viewer.clientDecodeUs;
    j["clientPipelineUs"] = viewer.clientPipelineUs;
    j["sentFps"] = viewer.sentFps;
    j["sentBitsPerSecond"] = viewer.sentBitsPerSecond;
    j["orderedFps"] = viewer.orderedFps;
    j["behind"] = viewer.behind;
    return j;
}

JsonOut viewerJson(const ScreenOverview::Viewer& viewer, const std::string& encoderName,
                   bool softwareEncoder) {
    JsonOut j;
    j["deviceId"] = viewer.deviceId;
    j["name"] = viewer.name;
    j.update(streamFiguresJson(viewer));
    StreamTelemetry tel;
    tel.captureUs = viewer.captureUs;
    tel.encodeUs = viewer.encodeUs;
    tel.hostQueueUs = viewer.hostQueueUs;
    tel.networkRttUs = viewer.roundTripUs;
    tel.clientDecodeUs = viewer.clientDecodeUs;
    tel.clientPipelineUs = viewer.clientPipelineUs;
    tel.fps = viewer.sentFps;
    tel.bitrateBps = viewer.sentBitsPerSecond;
    tel.targetBitrateBps = viewer.bitsPerSecond;
    tel.lossPerMillion = viewer.lossPerMillion;
    if (viewer.params.video) {
        tel.codec = viewer.params.video->codec;
        tel.hdr10 = viewer.params.video->hdr10;
        tel.displayMode = viewer.params.video->displayMode;
    } else {
        tel.displayMode = viewer.strategyActive;
    }
    tel.strategyActive = viewer.strategyActive;
    tel.soundStrategyActive = viewer.soundStrategyActive;
    tel.encoderName = encoderName;
    tel.softwareEncoder = softwareEncoder;
    j["telemetry"] = detail::telemetryJson(tel, /*omitNullLoss=*/true);
    return j;
}

JsonOut laneCountersJson(const LaneCounters& counters) {
    const auto read = [](const LaneCounters::Counter& counter) {
        return counter.load(std::memory_order_relaxed);
    };
    JsonOut j;
    j["framesSent"] = read(counters.framesSent);
    j["keyframesSent"] = read(counters.keyframesSent);
    j["bytesSent"] = read(counters.bytesSent);
    j["datagramsSent"] = read(counters.datagramsSent);
    j["datagramsNotSent"] = read(counters.datagramsNotSent);
    j["parityShardsSent"] = read(counters.parityShardsSent);
    j["repairShardsSent"] = read(counters.repairShardsSent);
    j["framesSkipped"] = read(counters.framesSkipped);
    j["soundPacketsSent"] = read(counters.soundPacketsSent);
    j["reportsReceived"] = read(counters.reportsReceived);
    j["datagramsReceived"] = read(counters.datagramsReceived);
    j["refusedMalformed"] = read(counters.refusedMalformed);
    j["refusedUnknownStream"] = read(counters.refusedUnknownStream);
    j["refusedReplay"] = read(counters.refusedReplay);
    j["refusedTag"] = read(counters.refusedTag);
    j["refusedNoRoom"] = read(counters.refusedNoRoom);
    j["pingsUnanswered"] = read(counters.pingsUnanswered);
    return j;
}

} // namespace

JsonOut screenOverviewJson(const ScreenOverview& overview) {
    JsonOut j;
    j["allowScreen"] = overview.allowed;
    j["supported"] = overview.support.screenSupported;
    j["available"] = overview.support.screenAvailable;
    j["soundSupported"] = overview.support.soundSupported;
    j["soundAvailable"] = overview.support.soundAvailable;
    j["unavailable"] = overview.unavailable;
    j["soundUnavailable"] = overview.soundUnavailable;
    j["reason"] = overview.reason;
    j["soundReason"] = overview.soundReason;
    j["soundOutput"] = overview.soundOutput;
    j["displayStrategyConfigured"] = displayStrategyName(overview.displayStrategyConfigured);
    j["displayStrategyActive"] = displayStrategyName(overview.displayStrategyActive);
    JsonOut strategies = JsonOut::array();
    for (const auto& opt : overview.strategies) {
        if (opt.id != nullptr && opt.id[0] != '\0') strategies.push_back(strategyOptionJson(opt));
    }
    j["strategies"] = std::move(strategies);
    j["virtualDisplayDriver"] = detail::vdisplayDriverJson(overview.virtualDisplayDriver);
    j["matchClientMode"] = overview.matchClientMode;
    j["refreshMultiplier"] = refreshMultiplierName(overview.refreshMultiplier);
    j["blankPhysicalSupported"] = overview.blankPhysicalSupported;
    j["blankPhysicalEnabled"] = overview.blankPhysicalEnabled;
    j["physicalMonitorsBlanked"] = overview.physicalMonitorsBlanked;
    j["blankConfirmPending"] = overview.blankConfirmPending;
    j["blankConfirmRemainingMs"] = overview.blankConfirmRemainingMs;
    j["hdrMode"] = hdrModeName(overview.hdrMode);
    j["hdr10Supported"] = overview.hdr10Supported;
    j["physicalDisplayId"] = overview.physicalDisplayId;
    JsonOut displays = JsonOut::array();
    for (size_t i = 0; i < overview.displays.size(); ++i) {
        displays.push_back(ownerDisplayJson(overview.displays[i], i));
    }
    j["displays"] = std::move(displays);
    j["soundStrategyConfigured"] = soundStrategyName(overview.soundStrategyConfigured);
    j["soundStrategyActive"] = soundStrategyName(overview.soundStrategyActive);
    JsonOut soundStrategies = JsonOut::array();
    for (const auto& opt : overview.soundStrategies) {
        if (opt.id != nullptr && opt.id[0] != '\0') {
            soundStrategies.push_back(strategyOptionJson(opt));
        }
    }
    j["soundStrategies"] = std::move(soundStrategies);
    j["soundFallbackFromMuteGuard"] = overview.soundFallbackFromMuteGuard;
    j["soundPeriodMs"] = overview.soundPeriodMs;
    j["capturedAudioChannels"] = overview.capturedAudioChannels;
    j["audioRecovering"] = overview.audioRecovering;
    j["soundStrategyLocked"] = overview.soundStrategyLocked;
    j["port"] = overview.port;
    j["portInSettings"] = overview.portInSettings;
    j["sendBufferBytes"] = overview.sendBufferBytes;
    j["source"] = detail::sourceJson(overview.screen);
    j["encoder"] = overview.encoder;
    j["captureStrategy"] = captureStrategyName(overview.captureStrategy);
    j["softwareEncoder"] = overview.softwareEncoder;
    j["fedoraStockMesa"] = overview.fedoraStockMesa;
    j["canChooseScreen"] = overview.canChooseScreen;
    j["apps"] = detail::appsJson(overview.apps, {});
    j["lookedFor"] = lookedForJson(overview.apps);
    j["app"] = detail::currentAppJson(overview.app, overview.appStarting);
    j["video"] = spotJson(overview.picture);
    j["audio"] = spotJson(overview.sound);
    j["audio"]["route"] = detail::routeName(overview.soundRoute);
    j["viewers"] = JsonOut::array();
    for (const ScreenOverview::Viewer& viewer : overview.viewers) {
        j["viewers"].push_back(viewerJson(viewer, overview.encoder, overview.softwareEncoder));
    }
    j["cast"] = nullptr;
    if (overview.cast && overview.castPicture) {
        j["cast"] = castInUseJson(*overview.cast, *overview.castPicture);
    }
    j["castEnded"] = nullptr;
    if (overview.castFailure) j["castEnded"] = namedCastEndedJson(*overview.castFailure);
    j["castBlocked"] = overview.castDevices.blocked;
    j["castDevices"] = castTargetsJson(overview.castDevices)["targets"];
    j["multiStream"] = detail::multiStreamViewJson(overview.multiStreamView, true);
    return j;
}

JsonOut screenCheckJson(const ScreenCheck& check) {
    JsonOut j;
    j["ok"] = check.ok();
    if (check.captured) j["source"] = detail::sourceJson(*check.captured);
    j["encoder"] = check.encoder;
    if (check.softwareEncoder) j["softwareEncoder"] = true;
    if (check.codec) j["codec"] = detail::codecName(*check.codec);
    j["frames"] = check.frames;
    if (check.meanEncodeUs) j["meanEncodeUs"] = *check.meanEncodeUs;
    if (check.heard) {
        j["sound"] = {{"sampleRate", AUDIO_SAMPLE_RATE}, {"channels", PC_SOUND_CHANNELS}};
    }
    j["sendBufferBytes"] = check.sendBufferBytes;
    if (!check.ok()) {
        j["failedStep"] = checkStepName(check.failedStep);
        j["reason"] = check.reason;
        j["detail"] = check.detail;
        j["code"] = check.code;
    }
    return j;
}

JsonOut screenDebugJson(IScreenServiceApi& screen) {
    const HostMediaSupport support = screen.mediaSupport();
    JsonOut j;
    j["available"] = support.screenAvailable;
    j["soundAvailable"] = support.soundAvailable;
    j["sendBufferBytes"] = screen.sendBufferBytes();
    const ScreenOverview overview = screen.overview();
    j["streams"] = JsonOut::array();
    for (const ScreenOverview::Viewer& viewer : overview.viewers) {
        j["streams"].push_back(streamFiguresJson(viewer));
    }
    if (overview.castPicture) j["cast"] = castPictureJson(*overview.castPicture);
    if (overview.castFailure) j["castEnded"] = castEndedJson(*overview.castFailure);
    j["lane"] = laneCountersJson(screen.counters());
    return j;
}

} // namespace satellite::screen
