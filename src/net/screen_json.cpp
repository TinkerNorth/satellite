// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared screen JSON formatting primitives used by screen_client_json.cpp and
// screen_admin_json.cpp.
#include "net/screen_json_internal.h"

namespace satellite::screen::detail {

const char* codecName(VideoCodec codec) {
    switch (codec) {
    case VideoCodec::H264:
        return "h264";
    case VideoCodec::Hevc:
        return "hevc";
    case VideoCodec::Av1:
        return "av1";
    case VideoCodec::PyroWave:
        return "pyrowave";
    }
    return "";
}

const char* cipherName(MediaCipher cipher) {
    switch (cipher) {
    case MediaCipher::Aes256Gcm:
        return "aes256gcm";
    case MediaCipher::ChaCha20Poly1305:
        return "chacha20poly1305";
    }
    return "";
}

const char* whereName(Where where) {
    switch (where) {
    case Where::None:
        return "none";
    case Where::Self:
        return "self";
    case Where::Other:
        return "other";
    case Where::Cast:
        return "cast";
    }
    return "";
}

const char* routeName(SoundRouteKind route) {
    switch (route) {
    case SoundRouteKind::Picture:
        return "picture";
    case SoundRouteKind::Device:
        return "device";
    case SoundRouteKind::None:
        return "none";
    }
    return "";
}

const char* endedWhatName(EndedWhat what) {
    switch (what) {
    case EndedWhat::Picture:
        return "picture";
    case EndedWhat::Sound:
        return "sound";
    }
    return "";
}

const char* standingName(cast::CastStanding standing) {
    switch (standing) {
    case cast::CastStanding::Off:
        return "off";
    case cast::CastStanding::Starting:
        return "starting";
    case cast::CastStanding::Showing:
        return "showing";
    case cast::CastStanding::Stalled:
        return "stalled";
    }
    return "";
}

const char* troubleName(cast::CastTrouble trouble) {
    switch (trouble) {
    case cast::CastTrouble::Unreachable:
        return "unreachable";
    case cast::CastTrouble::LinkLost:
        return "linkLost";
    case cast::CastTrouble::NotProven:
        return "notProven";
    case cast::CastTrouble::LaunchRefused:
        return "launchRefused";
    case cast::CastTrouble::LaunchFailed:
        return "launchFailed";
    case cast::CastTrouble::ReceiverSilent:
        return "receiverSilent";
    case cast::CastTrouble::ReceiverTooOld:
        return "receiverTooOld";
    case cast::CastTrouble::ReceiverClosed:
        return "receiverClosed";
    case cast::CastTrouble::InUse:
        return "inUse";
    case cast::CastTrouble::LeftAtTv:
        return "leftAtTv";
    case cast::CastTrouble::StreamFailed:
        return "streamFailed";
    }
    return "";
}

namespace {

JsonOut artVariantJson(const ArtVariantInfo& info, AppArtVariant variant) {
    JsonOut j;
    j["available"] = info.available;
    if (info.available && !info.etag.empty()) {
        j["etag"] = info.etag;
    } else {
        j["etag"] = nullptr;
    }
    const std::string_view aspect = !info.aspect.empty()
                                        ? std::string_view(info.aspect)
                                        : std::string_view(appArtVariantAspect(variant));
    if (info.available && !aspect.empty()) {
        j["aspect"] = std::string(aspect);
    } else {
        j["aspect"] = nullptr;
    }
    return j;
}

JsonOut shownAppJson(const ShownApp& shown, const std::string& desktopName) {
    JsonOut j = appJson(shown.app, desktopName);
    if (shown.closing) j["closing"] = true;
    if (shown.closeState != AppCloseState::None) {
        j["closeState"] = appCloseStateName(shown.closeState);
    }
    if (shown.closeState == AppCloseState::StillRunning) j["stillRunning"] = true;
    return j;
}

} // namespace

JsonOut appJson(const FoundApp& app, const std::string& desktopName) {
    JsonOut j;
    j["id"] = app.id;
    j["kind"] = app.kind;
    j["name"] = app.id == DESKTOP_APP_ID && !desktopName.empty() ? desktopName : app.name;
    j["running"] = app.running;
    const bool isDesktop = app.id == DESKTOP_APP_ID;
    j["source"] = isDesktop ? "system" : app.source;
    j["category"] = isDesktop ? "desktop" : app.category;
    if (app.steamAppId) {
        j["steamAppId"] = *app.steamAppId;
    } else {
        j["steamAppId"] = nullptr;
    }
    j["hasArt"] = app.hasArt;
    if (app.hasArt && !app.artEtag.empty()) {
        j["artEtag"] = app.artEtag;
    } else {
        j["artEtag"] = nullptr;
    }
    JsonOut art;
    art["cover"] = artVariantJson(app.art.cover, AppArtVariant::Capsule);
    art["hero"] = artVariantJson(app.art.hero, AppArtVariant::Hero);
    art["logo"] = artVariantJson(app.art.logo, AppArtVariant::Logo);
    art["icon"] = artVariantJson(app.art.icon, AppArtVariant::Icon);
    j["art"] = std::move(art);
    j["closable"] = isDesktop ? false : app.closable;
    j["sessionModeHint"] = isDesktop ? "desktop" : app.sessionModeHint;
    return j;
}

JsonOut libraryAppJson(const FoundApp& app, const std::string& desktopName) {
    JsonOut j = appJson(app, desktopName);
    const bool isDesktop = app.id == DESKTOP_APP_ID;
    const std::string resolvedName = isDesktop && !desktopName.empty() ? desktopName : app.name;
    j["sortTitle"] = app.sortTitle.empty() ? normalizeSortTitle(resolvedName) : app.sortTitle;
    j["installed"] = isDesktop ? true : app.installed;
    j["lastPlayed"] = isDesktop ? uint64_t{0} : app.lastPlayed;
    j["playtimeMinutes"] = isDesktop ? uint32_t{0} : app.playtimeMinutes;
    j["sizeOnDiskBytes"] = isDesktop ? uint64_t{0} : app.sizeOnDiskBytes;
    j["releaseYear"] = isDesktop ? uint16_t{0} : app.releaseYear;
    JsonOut genres = JsonOut::array();
    if (!isDesktop) {
        for (const std::string& genre : app.genres) genres.push_back(genre);
    }
    j["genres"] = std::move(genres);
    j["favorite"] = isDesktop ? false : app.favorite;
    j["hidden"] = isDesktop ? false : app.hidden;
    return j;
}

JsonOut appsJson(const std::vector<ShownApp>& apps, const std::string& desktopName) {
    JsonOut j = JsonOut::array();
    for (const ShownApp& shown : apps) j.push_back(shownAppJson(shown, desktopName));
    return j;
}

JsonOut currentAppJson(const std::optional<FoundApp>& app, bool starting) {
    if (!app) return nullptr;
    JsonOut j;
    j["id"] = app->id;
    j["state"] = starting ? "starting" : "running";
    return j;
}

JsonOut videoJson(const VideoParams& video) {
    JsonOut j;
    j["codec"] = codecName(video.codec);
    j["chroma"] = chromaSubsamplingName(video.chroma);
    j["width"] = video.width;
    j["height"] = video.height;
    j["fps"] = video.fps;
    j["hdr"] = hdrDynamicRangeName(video.hdr10);
    j["bitDepth"] = video.bitDepth;
    j["colorSpace"] = videoColorSpaceName(video.hdr10);
    j["displayMode"] = displayStrategyName(video.displayMode);
    j["virtualRefreshHz"] = video.virtualRefreshHz;
    j["cursorChannel"] = video.cursorChannel;
    j["fecMode"] = video.fecGf16 ? "gf16" : "gf8";
    return j;
}

JsonOut audioJson(uint8_t channels, std::optional<SoundStrategy> soundStrategy,
                  std::optional<uint8_t> capturedChannels, std::optional<bool> recovering,
                  std::optional<bool> soundStrategyLocked) {
    JsonOut j;
    j["codec"] = "opus";
    j["channels"] = channels;
    j["channelLayout"] = audioChannelLayoutName(channels);
    j["sampleRate"] = AUDIO_SAMPLE_RATE;
    j["frameUs"] = AUDIO_FRAME_US;
    j["bitrateKbps"] = audioBitrateKbpsForChannels(channels);
    if (soundStrategy) { j["soundStrategy"] = soundStrategyName(*soundStrategy); }
    if (capturedChannels) { j["capturedChannels"] = *capturedChannels; }
    if (recovering) { j["recovering"] = *recovering; }
    if (soundStrategyLocked) { j["soundStrategyLocked"] = *soundStrategyLocked; }
    return j;
}

JsonOut telemetryJson(const StreamTelemetry& tel, bool omitNullLoss) {
    JsonOut j;
    j["captureUs"] = tel.captureUs;
    j["encodeUs"] = tel.encodeUs;
    j["hostQueueUs"] = tel.hostQueueUs;
    j["networkRttUs"] = tel.networkRttUs;
    j["clientDecodeUs"] = tel.clientDecodeUs;
    j["clientPipelineUs"] = tel.clientPipelineUs;
    j["fps"] = tel.fps;
    j["bitrateBps"] = tel.bitrateBps;
    j["targetBitrateBps"] = tel.targetBitrateBps;
    if (tel.lossPerMillion) {
        j["lossPerMillion"] = *tel.lossPerMillion;
    } else if (!omitNullLoss) {
        j["lossPerMillion"] = nullptr;
    }
    j["codec"] = codecName(tel.codec);
    j["hdr"] = hdrDynamicRangeName(tel.hdr10);
    j["displayMode"] = displayStrategyName(tel.displayMode);
    j["strategyActive"] = displayStrategyName(tel.strategyActive);
    j["soundStrategyActive"] = soundStrategyName(tel.soundStrategyActive);
    j["encoderName"] = tel.encoderName;
    j["softwareEncoder"] = tel.softwareEncoder;
    return j;
}

JsonOut vdisplayDriverJson(const VirtualDisplayDriverInfo& driver) {
    JsonOut j;
    j["id"] = virtualDisplayDriverIdName(driver.id);
    j["installed"] = driver.installed;
    if (driver.version.empty()) {
        j["version"] = nullptr;
    } else {
        j["version"] = driver.version;
    }
    if (driver.bundledVersion.empty()) {
        j["bundledVersion"] = nullptr;
    } else {
        j["bundledVersion"] = driver.bundledVersion;
    }
    j["versionState"] = driverVersionStateName(driver.versionState);
    j["inDriverEncode"] = driver.inDriverEncode;
    j["maxRefreshHz"] = driver.maxRefreshHz;
    j["maxDisplays"] = driver.maxDisplays;
    return j;
}

JsonOut castDeviceJson(const CastDevice& device) {
    JsonOut j;
    j["id"] = device.target;
    j["kind"] = "cast";
    j["name"] = device.name;
    j["model"] = device.model;
    j["capabilityTier"] =
        device.capabilityTier.empty() ? std::string("cast-os") : device.capabilityTier;
    if (device.nativeDish) {
        JsonOut nd;
        nd["deviceId"] = device.nativeDish->deviceId;
        nd["name"] = device.nativeDish->name;
        nd["online"] = device.nativeDish->online;
        nd["platform"] = device.nativeDish->platform;
        j["nativeDish"] = std::move(nd);
    }
    return j;
}

JsonOut sourceJson(const HostScreen& screen) {
    JsonOut j;
    j["width"] = screen.width;
    j["height"] = screen.height;
    j["refreshHz"] = screen.refreshHz;
    return j;
}

} // namespace satellite::screen::detail
