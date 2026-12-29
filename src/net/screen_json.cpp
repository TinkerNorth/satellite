// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_json.h"

#include "core/hex.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace satellite::screen {

namespace {

constexpr std::string_view CAST_PREFIX = "cast:";
constexpr long MAX_PORT = 65535;
constexpr long MAX_SIDE = 65535; // also of a rate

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

// The code a page finds its words by.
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

// ---- the request -------------------------------------------------------------

template <typename Number>
bool readNumber(const Json& from, const char* key, long max, Number& out) {
    long value = 0;
    if (!jsonTryInt(from, key, value) || value < 1 || value > max) return false;
    out = static_cast<Number>(value);
    return true;
}

std::optional<PictureTarget> readPictureTarget(const std::string& text, std::string& cast) {
    if (text == "none") return PictureTarget::None;
    if (text == "self") return PictureTarget::Self;
    if (!text.starts_with(CAST_PREFIX)) return std::nullopt;
    cast = text;
    return PictureTarget::Cast;
}

std::optional<SoundTarget> readSoundTarget(const std::string& text) {
    if (text == "none") return SoundTarget::None;
    if (text == "self") return SoundTarget::Self;
    if (text == "picture") return SoundTarget::Picture;
    return std::nullopt;
}

bool lists(const Json& from, const char* key, std::string_view wanted) {
    const auto list = from.find(key);
    if (list == from.end() || !list->is_array()) return false;
    for (const Json& entry : *list) {
        if (entry.is_string() && entry.get_ref<const std::string&>() == wanted) return true;
    }
    return false;
}

bool readVideo(const Json& list, ViewerDescriptor& out) {
    if (!list.is_array()) return false;
    for (const Json& entry : list) {
        if (!entry.is_object()) return false;
        ViewerVideo video;
        const std::string codec = jsonStr(entry, "codec");
        if (codec == "hevc") {
            video.codec = VideoCodec::Hevc;
        } else if (codec == "av1") {
            video.codec = VideoCodec::Av1;
        } else if (codec == "pyrowave") {
            video.codec = VideoCodec::PyroWave;
        } else if (codec != "h264") {
            continue; // a newer viewer's, whatever else it says
        }
        if (!readNumber(entry, "maxWidth", MAX_SIDE, video.maxWidth) ||
            !readNumber(entry, "maxHeight", MAX_SIDE, video.maxHeight) ||
            !readNumber(entry, "maxFps", MAX_SIDE, video.maxFps)) {
            if (video.codec == VideoCodec::Av1 || video.codec == VideoCodec::PyroWave) {
                continue; // skip non-numeric/future-shaped codec descriptors
            }
            return false;
        }
        video.hdr10 = jsonBool(entry, "hdr10", false);
        video.chroma444 = lists(entry, "chroma", "444") || jsonStr(entry, "chroma") == "444";
        video.fecGf16 = lists(entry, "fec", "gf16");
        if (out.videoCount < ViewerDescriptor::MAX_VIDEO) out.video[out.videoCount++] = video;
    }
    return true;
}

bool readSalt(const Json& from, ViewerSalt& out) {
    const std::string text = jsonStr(from, "salt");
    if (text.size() != 2 * out.size()) return false;
    for (size_t i = 0; i < out.size(); i++) {
        const char* const pair = text.data() + 2 * i;
        const auto [end, error] = std::from_chars(pair, pair + 2, out[i], 16);
        if (error != std::errc{} || end != pair + 2) return false;
    }
    return true;
}

bool readViewer(const Json& from, ViewerDescriptor& out) {
    if (!from.is_object() || !readNumber(from, "port", MAX_PORT, out.port)) return false;
    if (!readSalt(from, out.salt)) return false;
    const auto video = from.find("video");
    if (video != from.end() && !readVideo(*video, out)) return false;
    const Json display = jsonObject(from, "display");
    if (!readNumber(display, "width", MAX_SIDE, out.displayWidth) ||
        !readNumber(display, "height", MAX_SIDE, out.displayHeight) ||
        !readNumber(display, "refreshHz", MAX_SIDE, out.displayRefreshHz)) {
        return false;
    }
    out.displayHdr10 = jsonBool(display, "hdr10", false);
    long maxNits = 0;
    if (jsonTryInt(display, "maxLuminanceNits", maxNits) && maxNits > 0 && maxNits <= 10000) {
        out.displayMaxLuminanceNits = static_cast<uint32_t>(maxNits);
    }
    out.cursor = jsonBool(from, "cursor", false);
    out.liveCodecSwitch = jsonBool(from, "liveCodecSwitch", false);
    const Json audio = jsonObject(from, "audio");
    // ERR-WIRE-01: canonical top-level viewer.liveAudioSwitch, with nested audio fallback.
    out.liveAudioSwitch =
        jsonBool(from, "liveAudioSwitch", jsonBool(audio, "liveAudioSwitch", false));
    if (lists(audio, "codecs", "opus")) {
        constexpr long MOST = std::numeric_limits<uint8_t>::max();
        if (!readNumber(audio, "maxChannels", MOST, out.maxAudioChannels)) return false;
        long preferred = 0;
        if (jsonTryInt(audio, "preferredChannels", preferred) &&
            (preferred == 2 || preferred == 6 || preferred == 8)) {
            out.preferredAudioChannels = static_cast<uint8_t>(preferred);
        }
    }
    out.runsAes256Gcm = lists(from, "aead", "aes256gcm");
    const std::string link = jsonStr(from, "link");
    if (link == "ethernet") out.link = ViewerLink::Ethernet;
    if (link == "usb") out.link = ViewerLink::Usb;
    return true;
}

// ---- the state -----------------------------------------------------------------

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

JsonOut shownAppJson(const ShownApp& shown, const std::string& desktopName) {
    JsonOut j = appJson(shown.app, desktopName);
    if (shown.closing) j["closing"] = true;
    if (shown.closeState != AppCloseState::None) {
        j["closeState"] = appCloseStateName(shown.closeState);
    }
    if (shown.closeState == AppCloseState::StillRunning) j["stillRunning"] = true;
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

JsonOut placeJson(Where where, const std::optional<CastDevice>& cast) {
    JsonOut j;
    j["on"] = whereName(where);
    if (where == Where::Cast && cast) {
        j["target"] = cast->target;
        j["name"] = cast->name;
    }
    return j;
}

// For the operator, who may read which device it is.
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

JsonOut audioJson(uint8_t channels, std::optional<SoundStrategy> soundStrategy = std::nullopt,
                  std::optional<uint8_t> capturedChannels = std::nullopt,
                  std::optional<bool> recovering = std::nullopt,
                  std::optional<bool> soundStrategyLocked = std::nullopt) {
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

JsonOut telemetryJson(const StreamTelemetry& tel, bool omitNullLoss = false) {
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

JsonOut streamJson(const ScreenDocument& document) {
    if (!document.view.stream) return nullptr;
    const StreamParams& params = document.view.stream->params;
    JsonOut j;
    j["id"] = document.view.stream->id;
    j["port"] = document.port;
    j["salt"] = hexEncode(document.salt.data(), document.salt.size());
    j["viewerTag"] = hexEncode(document.viewerTag.data(), document.viewerTag.size());
    j["aead"] = cipherName(params.cipher);
    if (params.video) j["video"] = videoJson(*params.video);
    if (params.audioChannels != 0) {
        j["audio"] = audioJson(params.audioChannels, document.soundStrategyActive,
                               document.capturedAudioChannels, document.audioRecovering,
                               document.soundStrategyLocked);
    }
    j["reportEveryFrames"] = params.reportEveryFrames;
    j["maxFrameBytes"] = STREAM_MAX_FRAME_BYTES;
    if (params.video && document.captureStrategy) {
        j["captureStrategy"] = captureStrategyName(*document.captureStrategy);
    }
    if (document.telemetry) j["telemetry"] = telemetryJson(*document.telemetry);
    return j;
}

JsonOut endedJson(const ScreenDocument& document) {
    if (!document.view.ended) return nullptr;
    JsonOut j;
    j["reason"] = endReasonName(document.view.ended->reason);
    j["what"] = endedWhatName(document.view.ended->what);
    j["app"] = nullptr;
    if (!document.endedApp.empty()) j["app"] = document.endedApp;
    j["epoch"] = document.view.ended->epoch;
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

template <typename Number>
void putKnown(JsonOut& into, const char* key, const std::optional<Number>& figure) {
    if (figure) into[key] = *figure;
}

// Only what the receiver has measured, and only the numbers.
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
    j["state"] = standingName(picture.standing);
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
    j["cause"] = troubleName(failure.trouble);
    return j;
}

JsonOut namedCastEndedJson(const ScreenOverview::CastFailure& failure) {
    JsonOut j;
    j["name"] = failure.name;
    j.update(castEndedJson(failure));
    j["detail"] = failure.why;
    return j;
}

JsonOut sourceJson(const HostScreen& screen) {
    JsonOut j;
    j["width"] = screen.width;
    j["height"] = screen.height;
    j["refreshHz"] = screen.refreshHz;
    return j;
}

JsonOut streamFiguresJson(const ScreenOverview::Viewer& viewer) {
    JsonOut j;
    j["opened"] = viewer.opened;
    j["aead"] = cipherName(viewer.params.cipher);
    if (viewer.params.video) {
        j["video"] = videoJson(*viewer.params.video);
        j["hdr"] = hdrDynamicRangeName(viewer.params.video->hdr10);
        j["displayMode"] = displayStrategyName(viewer.params.video->displayMode);
    }
    if (viewer.params.audioChannels != 0) {
        j["audio"] = audioJson(viewer.params.audioChannels, viewer.soundStrategyActive);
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
    j["telemetry"] = telemetryJson(tel, /*omitNullLoss=*/true);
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

static bool parseQuickSettingsFields(const Json& q, QuickSettings& qs,
                                     std::optional<SessionModeKind>* outSessionMode = nullptr) {
    if (!q.is_object()) { return false; }
    long v = 0;
    if ((jsonTryInt(q, "targetWidth", v) || jsonTryInt(q, "width", v)) &&
        (v == 0 || (v >= 2 && v <= MAX_SIDE))) {
        qs.targetWidth = static_cast<uint32_t>(v);
    }
    if ((jsonTryInt(q, "targetHeight", v) || jsonTryInt(q, "height", v)) &&
        (v == 0 || (v >= 2 && v <= MAX_SIDE))) {
        qs.targetHeight = static_cast<uint32_t>(v);
    }
    if (jsonTryInt(q, "maxWidth", v) && (v == 0 || (v >= 2 && v <= MAX_SIDE))) {
        qs.maxWidth = static_cast<uint32_t>(v);
    }
    if (jsonTryInt(q, "maxHeight", v) && (v == 0 || (v >= 2 && v <= MAX_SIDE))) {
        qs.maxHeight = static_cast<uint32_t>(v);
    }
    if ((jsonTryInt(q, "maxFps", v) || jsonTryInt(q, "fps", v)) &&
        (v == 0 || (v >= 1 && v <= MAX_SIDE))) {
        qs.maxFps = static_cast<uint32_t>(v);
    }
    if (jsonTryInt(q, "maxBitrateKbps", v) && (v == 0 || (v >= 5'000 && v <= 250'000))) {
        qs.maxBitrateKbps = static_cast<uint32_t>(v);
    } else if (q.contains("maxBitrateKbps") && jsonStr(q, "maxBitrateKbps") == "auto") {
        qs.maxBitrateKbps = 0U;
    }
    const std::string hdr = jsonStr(q, "hdr");
    if (hdr == "off" || hdr == "sdr") {
        qs.hdr = HdrMode::Sdr;
    } else if (hdr == "hdr10" || hdr == "on") {
        qs.hdr = HdrMode::Hdr10;
    } else if (hdr == "auto") {
        qs.hdr = HdrMode::Auto;
    }
    const std::string codec = jsonStr(q, "codec");
    if (codec == "auto") {
        qs.codec = CodecPreference::Auto;
    } else if (codec == "h264") {
        qs.codec = CodecPreference::H264;
    } else if (codec == "hevc") {
        qs.codec = CodecPreference::Hevc;
    } else if (codec == "av1") {
        qs.codec = CodecPreference::Av1;
    } else if (codec == "pyrowave") {
        qs.codec = CodecPreference::PyroWave;
    }
    const std::string chroma = jsonStr(q, "chroma");
    if (chroma == "420") {
        qs.chroma = ChromaSubsampling::Yuv420;
    } else if (chroma == "444") {
        qs.chroma = ChromaSubsampling::Yuv444;
    }
    if (jsonTryInt(q, "audioChannels", v) && v >= 0 && v <= AUDIO_MAX_CHANNELS) {
        qs.audioChannels = static_cast<uint8_t>(v);
    }
    if (const auto p = parsePacingMode(jsonStr(q, "pacingMode"))) { qs.pacingMode = p; }
    const std::string ds = jsonStr(q, "displayStrategy");
    if (ds == "auto") {
        qs.displayStrategy = DisplayStrategyPreference::Auto;
    } else if (ds == "virtual" || ds == "virtual_capture" || ds == "virtual_driver_encode") {
        qs.displayStrategy = DisplayStrategyPreference::Virtual;
    } else if (ds == "physical" || ds == "physical_mirror") {
        qs.displayStrategy = DisplayStrategyPreference::Physical;
    }
    const std::string ss = jsonStr(q, "soundStrategy");
    if (ss == "auto") {
        qs.soundStrategy = SoundStrategy::Auto;
    } else if (ss == "virtual_sink" || ss == "virtual") {
        qs.soundStrategy = SoundStrategy::VirtualSink;
    } else if (ss == "loopback_shared" || ss == "shared") {
        qs.soundStrategy = SoundStrategy::LoopbackShared;
    }
    if (outSessionMode != nullptr && !outSessionMode->has_value() && q.contains("sessionMode")) {
        const std::string sm = jsonStr(q, "sessionMode");
        if (sm == "auto" || sm == "game" || sm == "desktop") {
            *outSessionMode = parseSessionModeKind(sm);
        }
    }
    return true;
}

std::optional<AudioRouteMode> parseAudioRouteLoose(const std::string& route) {
    if (route == "muted") { return AudioRouteMode::Off; }
    return parseAudioRouteMode(route);
}

bool parseScreenRequest(const Json& body, ScreenRequest& out) {
    out = {};
    if (!body.is_object()) return false;
    // A value of another type reads as an empty string, which none of the three takes.
    if (body.contains("app")) {
        out.app = jsonStr(body, "app");
        if (out.app->empty()) return false;
    }
    if (body.contains("video")) {
        out.video = readPictureTarget(jsonStr(body, "video"), out.castTarget);
        if (!out.video) return false;
    }
    if (body.contains("audio")) {
        out.audio = readSoundTarget(jsonStr(body, "audio"));
        if (!out.audio) return false;
    }
    if (const auto keep = body.find("keep"); keep != body.end() && !keep->is_null()) {
        // Any other number is an id that is not live, which is not an error.
        if (!keep->is_number_unsigned()) return false;
        const uint64_t id = keep->get<uint64_t>();
        out.keep = id <= std::numeric_limits<uint32_t>::max() ? static_cast<uint32_t>(id) : 0;
    }
    if (const auto viewer = body.find("viewer"); viewer != body.end() && !viewer->is_null()) {
        ViewerDescriptor descriptor;
        if (!readViewer(*viewer, descriptor)) return false;
        out.viewer = descriptor;
    }
    if (body.contains("sessionMode")) {
        const std::string sm = jsonStr(body, "sessionMode");
        if (sm == "auto" || sm == "game" || sm == "desktop") {
            out.sessionMode = parseSessionModeKind(sm);
        }
    }
    if (body.contains("onGameExit")) {
        const std::string ge = jsonStr(body, "onGameExit");
        if (ge == "stop" || ge == "desktop" || ge == "launcher") {
            out.onGameExit = parseOnGameExit(ge);
        }
    }
    if (const auto qsIt = body.find("quickSettings"); qsIt != body.end() && !qsIt->is_null()) {
        QuickSettings qs;
        if (!parseQuickSettingsFields(*qsIt, qs, &out.sessionMode)) { return false; }
        out.quickSettings = std::move(qs);
    }
    if (!out.app && !out.video && !out.audio && !out.quickSettings && !out.sessionMode &&
        !out.onGameExit) {
        return false;
    }
    return true;
}

bool parseOverlayRequest(const Json& body, cast::StreamOverlayMode& out) {
    if (!body.is_object()) return false;
    const auto field = body.contains("overlay") ? body.find("overlay") : body.find("overlayMode");
    if (field == body.end() || !field->is_string()) return false;
    const std::optional<cast::StreamOverlayMode> parsed =
        cast::parseStreamOverlayMode(field->get_ref<const std::string&>());
    if (!parsed) return false;
    out = *parsed;
    return true;
}

bool parseCreateStreamRequest(const Json& body, CreateStreamRequest& out) {
    if (!body.is_object()) { return false; }
    out = {};
    out.takeOver = jsonBool(body, "takeOver", false);
    out.appId = jsonStr(body, "app");
    out.castTarget = jsonStr(body, "target");
    if (!out.castTarget.empty()) {
        if (!out.castTarget.starts_with("cast:")) { return false; }
        out.transport = StreamTransport::CastWebRtc;
    }

    if (body.contains("displaySource") && body["displaySource"].is_object()) {
        const Json& ds = body["displaySource"];
        const std::string mode = jsonStr(ds, "mode");
        if (mode == "attach") {
            out.displayMode = DisplayRequestMode::Attach;
        } else if (mode == "create_virtual") {
            out.displayMode = DisplayRequestMode::CreateVirtual;
        } else if (mode == "none") {
            out.displayMode = DisplayRequestMode::None;
        } else if (mode.empty() || mode == "auto") {
            out.displayMode = DisplayRequestMode::Auto;
        } else {
            return false;
        }
        out.targetDisplayId = jsonStr(ds, "displayId");
        long num = 0;
        if (jsonTryInt(ds, "width", num) && num >= 320 && num <= 7680) {
            out.virtualWidth = static_cast<uint32_t>(num);
        }
        if (jsonTryInt(ds, "height", num) && num >= 240 && num <= 4320) {
            out.virtualHeight = static_cast<uint32_t>(num);
        }
        if (jsonTryInt(ds, "refreshHz", num) && num >= 24 && num <= 240) {
            out.virtualRefreshHz = static_cast<uint32_t>(num);
        }
        out.virtualHdr10 = jsonBool(ds, "hdr10", false);
    }

    if (body.contains("audio") && body["audio"].is_object()) {
        const Json& au = body["audio"];
        const std::string route = jsonStr(au, "route");
        if (!route.empty()) {
            const auto parsed = parseAudioRouteLoose(route);
            if (!parsed) { return false; }
            out.audioRoute = *parsed;
        }
        const std::string src = jsonStr(au, "source");
        if (!src.empty()) {
            const auto parsed = parseAudioSourceKind(src);
            if (!parsed) { return false; }
            out.audioSource = *parsed;
        }
        long pid = 0;
        if (jsonTryInt(au, "targetPid", pid) && pid > 0) {
            out.audioTargetPid = static_cast<uint32_t>(pid);
        }
        const std::string ss = jsonStr(au, "soundStrategy");
        if (ss == "virtual_sink" || ss == "virtual") {
            out.soundStrategy = SoundStrategy::VirtualSink;
        } else if (ss == "loopback_shared" || ss == "shared") {
            out.soundStrategy = SoundStrategy::LoopbackShared;
        } else if (ss == "auto") {
            out.soundStrategy = SoundStrategy::Auto;
        }
    } else if (const std::string topRoute = jsonStr(body, "audioRoute"); !topRoute.empty()) {
        const auto parsed = parseAudioRouteLoose(topRoute);
        if (!parsed) { return false; }
        out.audioRoute = *parsed;
    }

    const std::string inputPolicy = jsonStr(body, "inputPolicy");
    if (!inputPolicy.empty()) {
        const auto parsed = parseInputControlMode(inputPolicy);
        if (!parsed) { return false; }
        out.requestedInputMode = parsed;
    }

    if (body.contains("viewer")) {
        ViewerDescriptor viewer;
        if (!readViewer(body["viewer"], viewer)) { return false; }
        out.viewer = viewer;
    }
    if (body.contains("quickSettings")) {
        if (!parseQuickSettingsFields(body["quickSettings"], out.quickSettings)) { return false; }
    }
    return true;
}

bool parsePatchStreamRequest(const Json& body, PatchStreamRequest& out) {
    if (!body.is_object()) { return false; }
    out = {};
    if (body.contains("displaySource") && body["displaySource"].is_object()) {
        const Json& ds = body["displaySource"];
        const std::string mode = jsonStr(ds, "mode");
        if (mode == "none") {
            out.displayMode = DisplayRequestMode::None;
        } else if (mode == "attach") {
            out.displayMode = DisplayRequestMode::Attach;
        } else if (mode == "create_virtual") {
            out.displayMode = DisplayRequestMode::CreateVirtual;
        } else if (mode == "auto") {
            out.displayMode = DisplayRequestMode::Auto;
        }
        const std::string dispId = jsonStr(ds, "displayId");
        if (!dispId.empty()) { out.targetDisplayId = dispId; }
    }
    if (body.contains("audio") && body["audio"].is_object()) {
        const Json& au = body["audio"];
        const std::string route = jsonStr(au, "route");
        if (!route.empty()) {
            const auto parsed = parseAudioRouteLoose(route);
            if (!parsed) { return false; }
            out.audioRoute = parsed;
        }
        const std::string src = jsonStr(au, "source");
        if (!src.empty()) {
            const auto parsed = parseAudioSourceKind(src);
            if (!parsed) { return false; }
            out.audioSource = parsed;
        }
        long pid = 0;
        if (jsonTryInt(au, "targetPid", pid) && pid >= 0) {
            out.audioTargetPid = static_cast<uint32_t>(pid);
        }
        const std::string ss = jsonStr(au, "soundStrategy");
        if (ss == "virtual_sink" || ss == "virtual") {
            out.soundStrategy = SoundStrategy::VirtualSink;
        } else if (ss == "loopback_shared" || ss == "shared") {
            out.soundStrategy = SoundStrategy::LoopbackShared;
        } else if (ss == "auto") {
            out.soundStrategy = SoundStrategy::Auto;
        }
    } else if (const std::string topRoute = jsonStr(body, "audioRoute"); !topRoute.empty()) {
        const auto parsed = parseAudioRouteLoose(topRoute);
        if (!parsed) { return false; }
        out.audioRoute = parsed;
    }
    if (body.contains("sessionMode")) {
        const std::string sm = jsonStr(body, "sessionMode");
        if (sm == "auto") {
            out.sessionMode = SessionModeKind::Auto;
        } else if (sm == "game") {
            out.sessionMode = SessionModeKind::Game;
        } else if (sm == "desktop") {
            out.sessionMode = SessionModeKind::Desktop;
        } else {
            return false;
        }
    }
    if (body.contains("quickSettings")) {
        QuickSettings qs;
        std::optional<SessionModeKind> qsSessionMode;
        if (!parseQuickSettingsFields(body["quickSettings"], qs, &qsSessionMode)) { return false; }
        if (qsSessionMode.has_value() && !out.sessionMode.has_value()) {
            out.sessionMode = qsSessionMode;
        }
        out.quickSettings = std::move(qs);
    }
    return out.displayMode.has_value() || out.targetDisplayId.has_value() ||
           out.audioRoute.has_value() || out.audioSource.has_value() ||
           out.audioTargetPid.has_value() || out.soundStrategy.has_value() ||
           out.sessionMode.has_value() || out.quickSettings.has_value();
}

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
    if (entry.params.video) j["video"] = videoJson(*entry.params.video);
    if (!entry.degradationReason.empty()) j["degradationReason"] = entry.degradationReason;
    j["softwareEncoder"] = entry.softwareEncoder;
    return j;
}

static JsonOut registryDisplayJson(const DisplaySourceState& d, bool includeFriendlyName) {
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

static JsonOut sessionSummaryJson(const SessionSummary& s) {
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

static JsonOut multiStreamViewJson(const DomainMultiStreamView& view, bool adminView) {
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

JsonOut streamsRosterJson(const DomainMultiStreamView& view, bool adminView) {
    JsonOut j = multiStreamViewJson(view, adminView);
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
    j["virtualDisplayDriver"] = vdisplayDriverJson(driver);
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
    j["apps"] = appsJson(document.apps, desktopName);
    j["app"] = currentAppJson(document.app, view.appStarting);
    j["video"] = placeJson(view.video, document.cast);
    if (view.video == Where::Cast) j["video"]["sentBy"] = view.castIsOwn ? "self" : "other";
    j["audio"] = placeJson(view.audio, document.cast);
    j["audio"]["route"] = routeName(view.soundRoute);
    if (view.stream) j["stream"] = streamJson(document);
    j["ended"] = endedJson(document);
    j["protocolVersion"] = PROTOCOL_VERSION;
    j["multiStream"] = multiStreamViewJson(document.multiStreamView, false);
    return j;
}

JsonOut screenLibraryJson(const ScreenService::LibraryDocument& library,
                          const std::string& desktopName) {
    JsonOut j;
    j["epoch"] = library.epoch;
    j["catalogVersion"] = library.catalogVersion;
    JsonOut arr = JsonOut::array();
    for (const FoundApp& app : library.apps) arr.push_back(libraryAppJson(app, desktopName));
    j["apps"] = std::move(arr);
    return j;
}

JsonOut castTargetsJson(const CastSearch& search) {
    JsonOut j;
    j["searching"] = search.searching;
    j["targets"] = JsonOut::array();
    for (const CastDevice& device : search.found) j["targets"].push_back(castDeviceJson(device));
    return j;
}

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
    j["virtualDisplayDriver"] = vdisplayDriverJson(overview.virtualDisplayDriver);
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
    j["source"] = sourceJson(overview.screen);
    j["encoder"] = overview.encoder;
    j["captureStrategy"] = captureStrategyName(overview.captureStrategy);
    j["softwareEncoder"] = overview.softwareEncoder;
    j["fedoraStockMesa"] = overview.fedoraStockMesa;
    j["canChooseScreen"] = overview.canChooseScreen;
    j["apps"] = appsJson(overview.apps, {});
    j["lookedFor"] = lookedForJson(overview.apps);
    j["app"] = currentAppJson(overview.app, overview.appStarting);
    j["video"] = spotJson(overview.picture);
    j["audio"] = spotJson(overview.sound);
    j["audio"]["route"] = routeName(overview.soundRoute);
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
    j["multiStream"] = multiStreamViewJson(overview.multiStreamView, true);
    return j;
}

JsonOut screenCheckJson(const ScreenCheck& check) {
    JsonOut j;
    j["ok"] = check.ok();
    if (check.captured) j["source"] = sourceJson(*check.captured);
    j["encoder"] = check.encoder;
    if (check.softwareEncoder) j["softwareEncoder"] = true;
    if (check.codec) j["codec"] = codecName(*check.codec);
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

JsonOut screenDebugJson(ScreenService& screen) {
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
