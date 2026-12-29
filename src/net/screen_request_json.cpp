// SPDX-License-Identifier: LGPL-3.0-or-later

// Screen request JSON parsers (v6/v7/v8 stream & overlay contracts).
#include "net/screen_json.h"

#include <charconv>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>

namespace satellite::screen {

namespace {

constexpr std::string_view CAST_PREFIX = "cast:";
constexpr long MAX_PORT = 65535;
constexpr long MAX_SIDE = 65535;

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
            continue;
        }
        if (!readNumber(entry, "maxWidth", MAX_SIDE, video.maxWidth) ||
            !readNumber(entry, "maxHeight", MAX_SIDE, video.maxHeight) ||
            !readNumber(entry, "maxFps", MAX_SIDE, video.maxFps)) {
            if (video.codec == VideoCodec::Av1 || video.codec == VideoCodec::PyroWave) {
                continue;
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

bool parseQuickSettingsFields(const Json& q, QuickSettings& qs,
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

} // namespace

bool parseScreenRequest(const Json& body, ScreenRequest& out) {
    out = {};
    if (!body.is_object()) return false;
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

} // namespace satellite::screen
