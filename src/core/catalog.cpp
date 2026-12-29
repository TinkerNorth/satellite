// SPDX-License-Identifier: LGPL-3.0-or-later
#include "catalog.h"

#include "json.h"
#include "types.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <string_view>

namespace satellite {

namespace {

std::string toLower(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string catalogStringFrom(const Json& lang, const Json& en, const std::string& key) {
    std::string v = jsonStr(lang, key.c_str());
    if (!v.empty()) return v;
    v = jsonStr(en, key.c_str());
    if (!v.empty()) return v;
    return key;
}

struct LangTag {
    std::string tag;
    double q;
};

std::string_view trimOws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Locale-independent RFC 9110 qvalue parser (0..1 with optional decimal digits).
bool parseQValue(std::string_view raw, double& out) {
    raw = trimOws(raw);
    if (raw.empty()) return false;
    const size_t dot = raw.find('.');
    const std::string_view intPart = (dot == std::string_view::npos) ? raw : raw.substr(0, dot);
    if (intPart.size() != 1 || (intPart[0] != '0' && intPart[0] != '1')) return false;
    int whole = 0;
    const auto [ip, iec] = std::from_chars(intPart.data(), intPart.data() + intPart.size(), whole);
    if (iec != std::errc{} || ip != intPart.data() + intPart.size()) return false;
    double val = static_cast<double>(whole);
    if (dot != std::string_view::npos) {
        const std::string_view fracPart = raw.substr(dot + 1);
        double scale = 0.1;
        for (char c : fracPart) {
            if (c < '0' || c > '9') return false;
            if (whole == 1 && c != '0') return false;
            val += static_cast<double>(c - '0') * scale;
            scale *= 0.1;
        }
    }
    if (!std::isfinite(val) || val < 0.0 || val > 1.0) return false;
    out = val;
    return true;
}

} // namespace

std::string resolveCatalogLocale(const std::string& acceptLanguage) {
    const auto& locales = catalogLocales();
    if (acceptLanguage.empty()) return locales[0];

    std::vector<LangTag> tags;
    size_t pos = 0;
    while (pos < acceptLanguage.size()) {
        size_t comma = acceptLanguage.find(',', pos);
        const std::string_view part(acceptLanguage.data() + pos,
                                    (comma == std::string::npos ? acceptLanguage.size() : comma) -
                                        pos);
        pos = comma == std::string::npos ? acceptLanguage.size() : comma + 1;

        double q = 1.0;
        bool excluded = false;
        size_t semi = part.find(';');
        const std::string_view tagView =
            trimOws(semi == std::string_view::npos ? part : part.substr(0, semi));
        while (semi != std::string_view::npos) {
            const size_t nextSemi = part.find(';', semi + 1);
            const std::string_view param =
                part.substr(semi + 1, nextSemi == std::string_view::npos ? std::string_view::npos
                                                                         : nextSemi - semi - 1);
            semi = nextSemi;
            const size_t eq = param.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view pname = trimOws(param.substr(0, eq));
            if (pname.size() == 1 && (pname[0] == 'q' || pname[0] == 'Q')) {
                double parsedQ = 0.0;
                if (!parseQValue(param.substr(eq + 1), parsedQ)) {
                    q = 0.0;
                } else if (parsedQ == 0.0) {
                    excluded = true;
                } else {
                    q = parsedQ;
                }
            }
        }
        if (excluded || tagView.empty()) continue;
        tags.push_back({std::string(tagView), q});
    }
    std::stable_sort(tags.begin(), tags.end(),
                     [](const LangTag& a, const LangTag& b) { return a.q > b.q; });

    for (const auto& t : tags) {
        const std::string lower = toLower(t.tag);
        if (lower == "*") return locales[0];
        for (const auto& loc : locales) {
            if (toLower(loc) == lower) return loc;
        }
        // Primary-subtag match: "de-AT" to "de"; also lets bare "pt" reach "pt-BR".
        const std::string primary = lower.substr(0, lower.find('-'));
        for (const auto& loc : locales) {
            const std::string locPrimary = toLower(loc.substr(0, loc.find('-')));
            if (locPrimary == primary) return loc;
        }
    }
    return locales[0];
}

std::string catalogString(const std::string& langJson, const std::string& enJson,
                          const std::string& key) {
    Json lang, en;
    if (!jsonParse(langJson, lang)) lang = Json::object();
    if (!jsonParse(enJson, en)) en = Json::object();
    return catalogStringFrom(lang, en, key);
}

const std::vector<std::string>& catalogImageSlugs() {
    static const std::vector<std::string> slugs = {"xbox360", "ds4", "dualsense", "switchpro",
                                                   "dualsenseedge"};
    return slugs;
}

const std::vector<std::string>& catalogStringKeys() {
    static const std::vector<std::string> keys = {
        "catalog.type.xbox360.name",
        "catalog.type.xbox360.shortName",
        "catalog.type.xbox360.description",
        "catalog.type.ds4.name",
        "catalog.type.ds4.shortName",
        "catalog.type.ds4.description",
        "catalog.type.dualsense.name",
        "catalog.type.dualsense.shortName",
        "catalog.type.dualsense.description",
        "catalog.type.switchpro.name",
        "catalog.type.switchpro.shortName",
        "catalog.type.switchpro.description",
        "catalog.type.dualsenseedge.name",
        "catalog.type.dualsenseedge.shortName",
        "catalog.type.dualsenseedge.description",
        "catalog.app.desktop.name",
    };
    return keys;
}

std::string catalogETag(const std::string& serverVersion, const std::string& locale,
                        long dbVersion) {
    return "\"" + serverVersion + "+" + locale + "+db" + std::to_string(dbVersion) + "\"";
}

namespace {

JsonOut featureJson(bool supported, const std::string& requires_ = "") {
    JsonOut j;
    j["supported"] = supported;
    if (supported && !requires_.empty()) j["requires"] = requires_;
    return j;
}

JsonOut featureJsonModes(bool supported, JsonOut modes) {
    JsonOut j;
    j["supported"] = supported;
    if (supported && !modes.empty()) j["modes"] = std::move(modes);
    return j;
}

// The extended buttons a type renders, by wire name in bit order. A type
// that renders none is unsupported and lists nothing, like a feature's modes.
JsonOut extendedButtonsJson(uint32_t bits) {
    JsonOut buttons = JsonOut::array();
    for (const auto& button : EXT_BUTTON_NAMES) {
        if ((bits & button.bit) != 0) buttons.push_back(button.name);
    }
    JsonOut j;
    j["supported"] = bits != 0;
    if (bits != 0) j["buttons"] = std::move(buttons);
    return j;
}

// Physical-pad identity this virtual type is the natural default for. Carried
// for a client-side matcher: the physical->virtual mapping policy lives here on
// the host, not in each client's switch. Current clients ignore it and default
// to the first offered type. Protocol constants, never localized; sdlType
// mirrors the clients' SDL_GameControllerType vocabulary, usb is lowercase
// "vid:pid" (an array admits more hardware revisions without a bump).
struct EmulatedType {
    const char* slug;
    const char* sdlType;
    // input.protocol.ref of the physical pad this type stands in for.
    const char* twinFamily;
    std::vector<std::string> usb;
};

// ds4 lists both revisions: ViGEm materializes the v1 identity (05c4),
// HIDMaestro's dualshock-4-v2 profiles the v2 (09cc), and only the v2 hardware
// carries the USB audio function the mic/speaker feature slugs describe. The
// Edge lists only itself, so a matcher never defaults another pad (a Steam
// Controller among them) to it.
const std::vector<EmulatedType>& emulatedTypes() {
    static const std::vector<EmulatedType> types = {
        {"xbox360", "xbox360", "xinput360", {"045e:028e"}},
        {"ds4", "ps4", "dualshock4", {"054c:05c4", "054c:09cc"}},
        {"dualsense", "ps5", "dualsense", {"054c:0ce6"}},
        {"switchpro", "switchpro", "switchProUsb", {"057e:2009"}},
        {"dualsenseedge", "ps5", "dualsense", {"054c:0df2"}},
    };
    return types;
}

const EmulatedType* findEmulatedType(const std::string& slug) {
    for (const EmulatedType& t : emulatedTypes()) {
        if (slug == t.slug) return &t;
    }
    return nullptr;
}

JsonOut emulatesJson(const std::string& slug, const ControllerDb& controllers) {
    JsonOut j;
    const EmulatedType* type = findEmulatedType(slug);
    if (type == nullptr) return j;
    j["sdlType"] = type->sdlType;
    JsonOut usb = JsonOut::array();
    for (const std::string& id : catalogEmulatedUsb(slug, controllers)) usb.push_back(id);
    j["usb"] = std::move(usb);
    return j;
}

JsonOut typeJson(int id, const std::string& slug, const Json& lang, const Json& en,
                 const std::string& serverVersion, const ControllerDb& controllers,
                 JsonOut features) {
    const std::string base = "catalog.type." + slug + ".";
    JsonOut j;
    j["id"] = id;
    j["slug"] = slug;
    j["name"] = catalogStringFrom(lang, en, base + "name");
    j["shortName"] = catalogStringFrom(lang, en, base + "shortName");
    j["description"] = catalogStringFrom(lang, en, base + "description");
    JsonOut image;
    image["href"] = "/api/catalog/images/" + slug;
    image["etag"] = "\"" + serverVersion + "\"";
    j["image"] = std::move(image);
    j["features"] = std::move(features);
    // Only offered types are built here, so emulates rides only offered types.
    JsonOut emulates = emulatesJson(slug, controllers);
    if (!emulates.empty()) j["emulates"] = std::move(emulates);
    return j;
}

} // namespace

std::string buildCatalogJson(const std::string& locale, const std::string& langJson,
                             const std::string& enJson, const std::string& serverVersion,
                             const CatalogBackendTraits& traits, const ControllerDb& controllers,
                             const HostMediaSupport& media) {
    Json lang, en;
    if (!jsonParse(langJson, lang)) lang = Json::object();
    if (!jsonParse(enJson, en)) en = Json::object();

    // Feature slugs, modes, and requires codes below are PROTOCOL CONSTANTS,
    // never localized (docs/contract.md localization boundary rule). DualSense
    // renders the DS4-shaped surface; its touchpad renders the "ds4" pad mode.
    auto ds4LikeFeatures = [](bool motion, const std::string& motionRequires, bool touchpad,
                              bool lightbar, bool triggerEffects, bool playerLeds, bool mic,
                              bool speaker, bool hapticAudio, uint32_t extButtons) {
        JsonOut f;
        f["rumble"] = featureJson(true);
        f["analogTriggers"] = featureJson(true);
        f["motion"] = featureJson(motion, motionRequires);
        f["lightbar"] = featureJson(lightbar);
        f["touchpad"] = featureJsonModes(touchpad, JsonOut::array({"ds4"}));
        f["triggerEffects"] = featureJson(triggerEffects);
        f["playerLeds"] = featureJson(playerLeds);
        f["mic"] = featureJson(mic);
        f["speaker"] = featureJson(speaker);
        f["hapticAudio"] = featureJson(hapticAudio);
        f["extendedButtons"] = extendedButtonsJson(extButtons);
        return f;
    };

    JsonOut j;
    j["locale"] = locale;
    j["protocolVersion"] = PROTOCOL_VERSION;
    j["serverVersion"] = serverVersion;
    j["catalogVersion"] = kCatalogVersion;
    // Only the types this backend can materialize: a backend that can't host a
    // native identity omits it rather than advertise an unbuildable pad.
    JsonOut types = JsonOut::array();
    if (traits.offersXbox) {
        JsonOut xbox;
        xbox["rumble"] = featureJson(true);
        xbox["analogTriggers"] = featureJson(true);
        xbox["motion"] = featureJson(false);
        xbox["lightbar"] = featureJson(false);
        xbox["touchpad"] = featureJson(false);
        xbox["triggerEffects"] = featureJson(false);
        xbox["playerLeds"] = featureJson(false);
        xbox["mic"] = featureJson(false);
        xbox["speaker"] = featureJson(false);
        xbox["hapticAudio"] = featureJson(false);
        xbox["extendedButtons"] = extendedButtonsJson(traits.xboxExtButtons);
        types.push_back(
            typeJson(0, "xbox360", lang, en, serverVersion, controllers, std::move(xbox)));
    }
    if (traits.offersDS4) {
        // DS4 has no adaptive triggers and no player LEDs (lightbar only), but
        // the v2 pad does carry a headset audio function, so mic/speaker ride
        // the traits like the rest.
        types.push_back(
            typeJson(1, "ds4", lang, en, serverVersion, controllers,
                     ds4LikeFeatures(traits.ds4MotionSupported, traits.ds4MotionRequires,
                                     traits.ds4TouchpadSupported, traits.ds4LightbarSupported,
                                     false, false, traits.ds4MicSupported,
                                     traits.ds4SpeakerSupported, false, traits.ds4ExtButtons)));
    }
    if (traits.offersDualSense) {
        types.push_back(typeJson(
            2, "dualsense", lang, en, serverVersion, controllers,
            ds4LikeFeatures(traits.dualsenseMotionSupported, traits.dualsenseMotionRequires,
                            traits.dualsenseTouchpadSupported, traits.dualsenseLightbarSupported,
                            traits.dualsenseTriggerEffectsSupported,
                            traits.dualsensePlayerLedsSupported, traits.dualsenseMicSupported,
                            traits.dualsenseSpeakerSupported, traits.dualsenseHapticAudioSupported,
                            traits.dualsenseExtButtons)));
    }
    if (traits.offersSwitchPro) {
        // Switch Pro: motion, no analog triggers, no touchpad, no light bar.
        JsonOut sw;
        sw["rumble"] = featureJson(true);
        sw["analogTriggers"] = featureJson(false);
        sw["motion"] = featureJson(traits.switchProMotionSupported, traits.switchProMotionRequires);
        sw["lightbar"] = featureJson(false);
        sw["touchpad"] = featureJson(false);
        sw["triggerEffects"] = featureJson(false);
        sw["playerLeds"] = featureJson(traits.switchProPlayerLedsSupported);
        sw["mic"] = featureJson(false);
        sw["speaker"] = featureJson(false);
        sw["hapticAudio"] = featureJson(false);
        sw["extendedButtons"] = extendedButtonsJson(traits.switchProExtButtons);
        types.push_back(
            typeJson(3, "switchpro", lang, en, serverVersion, controllers, std::move(sw)));
    }
    if (traits.offersDualSenseEdge) {
        // Last on purpose: a client defaults to the first offered type, and the
        // Edge is never the default.
        types.push_back(typeJson(
            4, "dualsenseedge", lang, en, serverVersion, controllers,
            ds4LikeFeatures(
                traits.dualsenseEdgeMotionSupported, traits.dualsenseEdgeMotionRequires,
                traits.dualsenseEdgeTouchpadSupported, traits.dualsenseEdgeLightbarSupported,
                traits.dualsenseEdgeTriggerEffectsSupported,
                traits.dualsenseEdgePlayerLedsSupported, traits.dualsenseEdgeMicSupported,
                traits.dualsenseEdgeSpeakerSupported, traits.dualsenseEdgeHapticAudioSupported,
                traits.dualsenseEdgeExtButtons)));
    }
    j["controllerTypes"] = std::move(types);

    // What the HOST can be driven to do, independent of any slot. Slugs and mode
    // values are protocol constants. mouseControl.modes enumerates the valid
    // descriptor touchpadMode values; rumble (RECEIVE) and keyboardControl (SEND)
    // let the client gate those host paths.
    JsonOut mouseControl;
    mouseControl["supported"] = traits.mouseControlSupported;
    mouseControl["modes"] = JsonOut::array({"off", "ds4", "mouse"});
    JsonOut keyboardControl;
    keyboardControl["supported"] = traits.keyboardControlSupported;
    JsonOut rumble;
    rumble["supported"] = traits.rumbleSupported;
    JsonOut host;
    host["mouseControl"] = std::move(mouseControl);
    host["keyboardControl"] = std::move(keyboardControl);
    host["rumble"] = std::move(rumble);
    host["screen"]["supported"] = media.screenSupported;
    host["sound"]["supported"] = media.soundSupported;
    j["hostFeatures"] = std::move(host);
    return jsonDump(j);
}

namespace {

// The usable records decide: listed when one of the twin family carries the
// id. An id only inert records carry keeps the build's own row (contract
// §6.6): listed, as compiled.
bool twinCarries(const EmulatedType& type, const std::string& id, const ControllerDb& controllers) {
    bool anyUsable = false;
    bool anyInert = false;
    for (const ControllerRecord* record : controllers.findAll(id)) {
        if (record->inert) {
            anyInert = true;
            continue;
        }
        anyUsable = true;
        if (record->family == type.twinFamily) return true;
    }
    return anyInert && !anyUsable;
}

} // namespace

std::vector<std::string> catalogEmulatedUsb(const std::string& slug,
                                            const ControllerDb& controllers) {
    std::vector<std::string> usb;
    const EmulatedType* type = findEmulatedType(slug);
    if (type == nullptr) return usb;
    for (const std::string& id : type->usb) {
        if (twinCarries(*type, id, controllers)) usb.push_back(id);
    }
    return usb;
}

namespace {

JsonOut strategyOptionJson(const screen::StrategyOptionStatus& option) {
    JsonOut j;
    j["id"] = option.id != nullptr ? option.id : "";
    j["supported"] = option.supported;
    j["available"] = option.available;
    if (option.reason == screen::StrategyReason::None) {
        j["reason"] = nullptr;
    } else {
        j["reason"] = screen::strategyReasonName(option.reason);
    }
    return j;
}

JsonOut vdisplayDriverJson(const screen::VirtualDisplayDriverInfo& driver) {
    JsonOut j;
    j["id"] = screen::virtualDisplayDriverIdName(driver.id);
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
    j["versionState"] = screen::driverVersionStateName(driver.versionState);
    j["inDriverEncode"] = driver.inDriverEncode;
    j["maxRefreshHz"] = driver.maxRefreshHz;
    return j;
}

JsonOut publicDisplayJson(const screen::DisplayDescriptor& display, size_t index) {
    JsonOut j;
    j["id"] = display.id;
    j["label"] = display.label.empty() ? ("Display " + std::to_string(index + 1)) : display.label;
    j["width"] = display.width;
    j["height"] = display.height;
    j["refreshHz"] = display.refreshHz;
    j["hdr10"] = display.hdr10;
    j["primary"] = display.primary;
    j["virtual"] = display.isVirtual;
    return j;
}

} // namespace

JsonOut buildHostBlockJsonObj(const CatalogBackendTraits& traits, bool backendAvailable,
                              bool allowMouseControl, const HostMediaSupport& media,
                              bool allowScreen, const HostMediaCapabilities* mediaCaps) {
    // Pointer injection on platforms like Windows (SendInput) does not depend
    // on virtual gamepad bus availability; Linux uinput shares /dev/uinput.
    // macOS machid/none has mouseControlSupported == false.
    const bool pointerAvailable =
        traits.mouseControlSupported && (!traits.mouseControlRequiresBus || backendAvailable);
    const bool mouseLive = pointerAvailable && allowMouseControl;
    const bool rumbleLive = backendAvailable && traits.rumbleSupported;

    JsonOut catalog;
    catalog["supported"] = true;
    JsonOut mouseControl;
    mouseControl["supported"] = traits.mouseControlSupported;
    mouseControl["available"] = mouseLive;
    JsonOut keyboardControl;
    keyboardControl["supported"] = traits.keyboardControlSupported;
    JsonOut rumble;
    rumble["supported"] = traits.rumbleSupported;
    rumble["available"] = rumbleLive;

    JsonOut j;
    j["catalog"] = std::move(catalog);
    j["mouseControl"] = std::move(mouseControl);
    j["keyboardControl"] = std::move(keyboardControl);
    j["rumble"] = std::move(rumble);
    j["screen"]["supported"] = media.screenSupported;
    j["screen"]["available"] = media.screenSupported && media.screenAvailable && allowScreen;
    j["sound"]["supported"] = media.soundSupported;
    j["sound"]["available"] = media.soundSupported && media.soundAvailable && allowScreen;
    if (mediaCaps != nullptr) {
        const HostScreenCapabilities& sc = mediaCaps->screen;
        j["screen"]["strategyConfigured"] = screen::displayStrategyName(sc.strategyConfigured);
        j["screen"]["strategyActive"] = screen::displayStrategyName(sc.strategyActive);
        JsonOut screenStrategies = JsonOut::array();
        for (const auto& opt : sc.strategies) {
            if (opt.id != nullptr && opt.id[0] != '\0') {
                screenStrategies.push_back(strategyOptionJson(opt));
            }
        }
        j["screen"]["strategies"] = std::move(screenStrategies);
        j["screen"]["virtualDisplayDriver"] = vdisplayDriverJson(sc.virtualDisplayDriver);
        j["screen"]["hdrMode"] = screen::hdrModeName(sc.hdrMode);
        j["screen"]["hdr10Supported"] = sc.hdr10Supported;
        j["screen"]["matchClientMode"] = sc.matchClientMode;
        j["screen"]["refreshMultiplier"] = screen::refreshMultiplierName(sc.refreshMultiplier);
        j["screen"]["blankPhysicalSupported"] = sc.blankPhysicalSupported;
        j["screen"]["blankPhysicalEnabled"] = sc.blankPhysicalEnabled;
        j["screen"]["encoderName"] = sc.encoderName;
        j["screen"]["softwareEncoder"] = sc.softwareEncoder;
        JsonOut displays = JsonOut::array();
        for (size_t i = 0; i < sc.displays.size(); ++i) {
            displays.push_back(publicDisplayJson(sc.displays[i], i));
        }
        j["screen"]["displays"] = std::move(displays);

        JsonOut codecs = JsonOut::array();
        JsonOut encoders = JsonOut::array();
        bool chroma444 = false;
        bool pyrowave = false;
        for (const screen::HostEncoder& enc : sc.encoders) {
            const char* name = screen::videoCodecName(enc.codec);
            if (name != nullptr && name[0] != '\0') {
                const bool seen = std::any_of(codecs.begin(), codecs.end(), [&](const JsonOut& c) {
                    return c.is_string() && c.get_ref<const std::string&>() == name;
                });
                if (!seen) codecs.push_back(name);
            }
            JsonOut encObj;
            encObj["codec"] = name != nullptr ? name : "";
            encObj["maxWidth"] = enc.maxWidth;
            encObj["maxHeight"] = enc.maxHeight;
            encObj["hdr10"] = enc.hdr10;
            encObj["chroma444"] = enc.chroma444;
            encoders.push_back(std::move(encObj));
            if (enc.chroma444) chroma444 = true;
            if (enc.codec == screen::VideoCodec::PyroWave) pyrowave = true;
        }
        j["screen"]["codecs"] = std::move(codecs);
        j["screen"]["encoders"] = std::move(encoders);
        j["screen"]["chroma444"] = chroma444;
        j["screen"]["pyrowave"] = pyrowave;
        j["screen"]["virtualDisplayMaxWidth"] = sc.virtualDisplayMaxWidth;
        j["screen"]["virtualDisplayMaxHeight"] = sc.virtualDisplayMaxHeight;
        j["screen"]["virtualDisplayMaxRefreshHz"] = sc.virtualDisplayMaxRefreshHz;
        j["screen"]["physicalMaxRefreshHz"] = sc.physicalMaxRefreshHz;
        j["screen"]["liveReconfigureSupported"] = sc.liveReconfigureSupported;
        j["screen"]["pacingModes"] = JsonOut::array({"lowest_latency", "balanced", "smooth"});

        const HostSoundCapabilities& ac = mediaCaps->sound;
        j["sound"]["strategyConfigured"] = screen::soundStrategyName(ac.strategyConfigured);
        j["sound"]["strategyActive"] = screen::soundStrategyName(ac.strategyActive);
        JsonOut soundStrategies = JsonOut::array();
        for (const auto& opt : ac.strategies) {
            if (opt.id != nullptr && opt.id[0] != '\0') {
                soundStrategies.push_back(strategyOptionJson(opt));
            }
        }
        j["sound"]["strategies"] = std::move(soundStrategies);
        j["sound"]["periodMs"] = ac.periodMs;
    }
    return j;
}

std::string buildHostBlockJson(const CatalogBackendTraits& traits, bool backendAvailable,
                               bool allowMouseControl, const HostMediaSupport& media,
                               bool allowScreen, const HostMediaCapabilities* mediaCaps) {
    return jsonDump(buildHostBlockJsonObj(traits, backendAvailable, allowMouseControl, media,
                                          allowScreen, mediaCaps));
}

} // namespace satellite
