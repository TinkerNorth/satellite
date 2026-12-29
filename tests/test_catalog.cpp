// SPDX-License-Identifier: LGPL-3.0-or-later

// core/catalog: Accept-Language resolution, catalog JSON shape, ETag, and the
// locale completeness gate: every controller-TYPE string must resolve in every
// supported locale (mirror of Android's MissingTranslation lint), while
// feature/mode slugs stay machine-readable protocol constants.
#include "../src/core/backend_registry.h"
#include "../src/core/catalog.h"
#include "../src/core/controller_db.h"
#include "../src/core/json.h"
#include "../src/core/types.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "test_util.h"

using namespace satellite;

namespace {
constexpr uint32_t EDGE_PADDLES = EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE1 |
                                  EXT_BUTTON_RIGHT_PADDLE2 | EXT_BUTTON_LEFT_PADDLE2;
} // namespace

static std::string readFileAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    return {(std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()};
}

static std::string langPath(const std::string& locale) {
    return std::string(WEB_LANG_DIR) + "/" + locale + ".json";
}

// The controller database web/controllers/v1 ships, the one a fresh install
// serves the catalog from.
static const ControllerDb& bundledDb() {
    static const ControllerDb db = [] {
        ControllerDb parsed;
        parseControllerDb(readFileAll(std::string(WEB_DIR) + "/controllers/v1/controllers.json"),
                          parsed);
        return parsed;
    }();
    return db;
}

static std::vector<std::string> controllerTypeElems(const std::string& json,
                                                    std::vector<long>& ids) {
    std::vector<std::string> out;
    ids.clear();
    nlohmann::ordered_json p = nlohmann::ordered_json::parse(json, nullptr, /*exceptions=*/false);
    if (!p.is_discarded() && p.contains("controllerTypes") && p["controllerTypes"].is_array()) {
        for (const auto& t : p["controllerTypes"]) {
            out.push_back(t.dump());
            ids.push_back(t.value("id", -1L));
        }
    }
    return out;
}

static void test_resolveLocale_exactMatch() {
    TEST("resolveCatalogLocale: exact tags, case-insensitive");
    EXPECT_EQ(resolveCatalogLocale("en"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("de"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("DE"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("pt-BR"), std::string("pt-BR"));
    EXPECT_EQ(resolveCatalogLocale("pt-br"), std::string("pt-BR"));
}

static void test_resolveLocale_primarySubtag() {
    TEST("resolveCatalogLocale: primary-subtag fallback");
    EXPECT_EQ(resolveCatalogLocale("de-AT"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("es-MX"), std::string("es"));
    EXPECT_EQ(resolveCatalogLocale("pt"), std::string("pt-BR"));
    EXPECT_EQ(resolveCatalogLocale("pt-PT"), std::string("pt-BR"));
}

static void test_resolveLocale_qValueOrdering() {
    TEST("resolveCatalogLocale: q-values order the candidates");
    EXPECT_EQ(resolveCatalogLocale("fr;q=0.5, de;q=0.9"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("ja, fr;q=0.8, en;q=0.1"), std::string("fr"));
    EXPECT_EQ(resolveCatalogLocale("de-DE, de;q=0.9, en;q=0.8"), std::string("de"));
}

static void test_resolveLocale_fallbackEn() {
    TEST("resolveCatalogLocale: unknown/empty/wildcard fall back to en");
    EXPECT_EQ(resolveCatalogLocale(""), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("ja"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("*"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("zh-CN, ko;q=0.5"), std::string("en"));
}

static void test_catalogETag_shape() {
    TEST("catalogETag: version+locale+dbVersion, quoted");
    EXPECT_EQ(catalogETag("1.6.0", "de", 1), std::string("\"1.6.0+de+db1\""));
    EXPECT(catalogETag("1.6.0", "de", 1) != catalogETag("1.6.0", "en", 1));
    EXPECT(catalogETag("1.6.0", "de", 1) != catalogETag("1.6.1", "de", 1));
    EXPECT(catalogETag("1.6.0", "de", 1) != catalogETag("1.6.0", "de", 2));
}

static void test_catalogJson_structure() {
    TEST("buildCatalogJson: ids match the wire enum, slugs and layers correct");
    // Windows-union shape: ds4 via the preferred kernel backend, dualsense +
    // switchpro via hidmaestro, each with its own requires code.
    CatalogBackendTraits traits;
    traits.ds4MotionSupported = true;
    traits.ds4MotionRequires = "vigembus>=1.17";
    traits.ds4TouchpadSupported = true;
    traits.ds4LightbarSupported = true;
    traits.dualsenseMotionSupported = true;
    traits.dualsenseMotionRequires = "hidmaestro>=1.7";
    traits.dualsenseTouchpadSupported = true;
    traits.dualsenseLightbarSupported = true;
    traits.switchProMotionSupported = true;
    traits.switchProMotionRequires = "hidmaestro>=1.7";
    traits.dualsenseTriggerEffectsSupported = true;
    traits.dualsensePlayerLedsSupported = true;
    traits.switchProPlayerLedsSupported = true;
    traits.ds4MicSupported = true;
    traits.ds4SpeakerSupported = true;
    traits.dualsenseMicSupported = true;
    traits.dualsenseSpeakerSupported = true;
    traits.switchProExtButtons = EXT_BUTTON_MISC1;
    traits.dualsenseEdgeMotionSupported = true;
    traits.dualsenseEdgeMotionRequires = "hidmaestro>=1.7";
    traits.dualsenseEdgeTouchpadSupported = true;
    traits.dualsenseEdgeLightbarSupported = true;
    traits.dualsenseEdgeTriggerEffectsSupported = true;
    traits.dualsenseEdgePlayerLedsSupported = true;
    traits.dualsenseEdgeMicSupported = true;
    traits.dualsenseEdgeSpeakerSupported = true;
    traits.dualsenseEdgeHapticAudioSupported = true;
    traits.dualsenseEdgeExtButtons = EDGE_PADDLES;
    traits.mouseControlSupported = true;
    traits.rumbleSupported = true;
    traits.offersXbox = true;
    traits.offersDS4 = true;
    traits.offersDualSense = true;
    traits.offersSwitchPro = true;
    traits.offersDualSenseEdge = true;

    const std::string enJson = readFileAll(langPath("en"));
    EXPECT(!enJson.empty());
    std::string json = buildCatalogJson("en", enJson, enJson, "1.6.0", traits, bundledDb());

    // Resolved locale echoed; version present.
    EXPECT(json.find("\"locale\":\"en\"") != std::string::npos);
    EXPECT(json.find("\"serverVersion\":\"1.6.0\"") != std::string::npos);
    EXPECT(json.find("\"protocolVersion\":8") != std::string::npos);
    EXPECT(json.find("\"catalogVersion\":2") != std::string::npos);

    // Catalog ids ARE the wire enum values (0 = xbox360, 1 = ds4).
    std::vector<long> ids;
    auto types = controllerTypeElems(json, ids);
    EXPECT_EQ(types.size(), size_t{5});
    if (types.size() == 5) {
        EXPECT_EQ(ids[0], 0L);
        EXPECT(types[0].find("\"slug\":\"xbox360\"") != std::string::npos);
        EXPECT_EQ(ids[1], 1L);
        EXPECT(types[1].find("\"slug\":\"ds4\"") != std::string::npos);
        EXPECT_EQ(ids[2], 2L);
        EXPECT(types[2].find("\"slug\":\"dualsense\"") != std::string::npos);
        EXPECT_EQ(ids[3], 3L);
        EXPECT(types[3].find("\"slug\":\"switchpro\"") != std::string::npos);
        // Image hrefs are served by the satellite itself (offline-capable).
        EXPECT(types[0].find("/api/catalog/images/xbox360") != std::string::npos);
        EXPECT(types[1].find("/api/catalog/images/ds4") != std::string::npos);
        EXPECT(types[2].find("/api/catalog/images/dualsense") != std::string::npos);
        EXPECT(types[3].find("/api/catalog/images/switchpro") != std::string::npos);
        // Structured requires code on DS4 motion, never prose.
        EXPECT(types[1].find("\"requires\":\"vigembus>=1.17\"") != std::string::npos);
        // Xbox 360 has no motion/lightbar/touchpad.
        EXPECT(types[0].find("\"motion\":{\"supported\":false}") != std::string::npos);
        // The DS4 touchpad advertises its pad mode explicitly (read, not inferred).
        EXPECT(types[1].find("\"touchpad\":{\"supported\":true,\"modes\":[\"ds4\"]}") !=
               std::string::npos);
        // DualSense renders the DS4-shaped surface (touchpad + pad mode) but
        // carries its own backend's requires code.
        EXPECT(types[2].find("\"touchpad\":{\"supported\":true,\"modes\":[\"ds4\"]}") !=
               std::string::npos);
        EXPECT(types[2].find("\"requires\":\"hidmaestro>=1.7\"") != std::string::npos);
        // Switch Pro: motion (with its backend's requires code), but no analog
        // triggers and no touchpad.
        EXPECT(types[3].find("\"analogTriggers\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[3].find("\"touchpad\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[3].find("\"motion\":{\"supported\":true,\"requires\":\"hidmaestro>=1.7\"}") !=
               std::string::npos);
        // Raw-output surfaces: DualSense alone carries trigger effects; player
        // LEDs ride DualSense and Switch Pro; DS4/Xbox carry neither.
        EXPECT(types[2].find("\"triggerEffects\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[2].find("\"playerLeds\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[3].find("\"triggerEffects\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[3].find("\"playerLeds\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[1].find("\"triggerEffects\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[1].find("\"playerLeds\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[0].find("\"triggerEffects\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[0].find("\"playerLeds\":{\"supported\":false}") != std::string::npos);
        // Controller audio: only the two Sony pads have their own speaker and
        // microphone endpoints to emulate. Xbox and Switch Pro have neither.
        EXPECT(types[1].find("\"mic\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[1].find("\"speaker\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[2].find("\"mic\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[2].find("\"speaker\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[0].find("\"mic\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[0].find("\"speaker\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[3].find("\"mic\":{\"supported\":false}") != std::string::npos);
        EXPECT(types[3].find("\"speaker\":{\"supported\":false}") != std::string::npos);
        // Extended buttons: the Switch Pro renders misc1 as Capture; the rest
        // have nowhere to put one.
        EXPECT(types[3].find("\"extendedButtons\":{\"supported\":true,\"buttons\":[\"misc1\"]}") !=
               std::string::npos);
        for (size_t i = 0; i < 3; i++) {
            EXPECT(types[i].find("\"extendedButtons\":{\"supported\":false}") != std::string::npos);
        }
        // emulates: physical-pad hint per offered type, protocol constants (ordered
        // sdlType then usb). What a future client-side matcher keys a default off.
        EXPECT(types[0].find("\"emulates\":{\"sdlType\":\"xbox360\",\"usb\":[\"045e:028e\"]}") !=
               std::string::npos);
        EXPECT(types[1].find(
                   "\"emulates\":{\"sdlType\":\"ps4\",\"usb\":[\"054c:05c4\",\"054c:09cc\"]}") !=
               std::string::npos);
        EXPECT(types[2].find("\"emulates\":{\"sdlType\":\"ps5\",\"usb\":[\"054c:0ce6\"]}") !=
               std::string::npos);
        EXPECT(types[3].find("\"emulates\":{\"sdlType\":\"switchpro\",\"usb\":[\"057e:2009\"]}") !=
               std::string::npos);
        // The DualSense Edge: the DualSense's surface plus its four back
        // buttons, emulating only the Edge itself.
        EXPECT_EQ(ids[4], 4L);
        EXPECT(types[4].find("\"slug\":\"dualsenseedge\"") != std::string::npos);
        EXPECT(types[4].find("/api/catalog/images/dualsenseedge") != std::string::npos);
        EXPECT(types[4].find("\"requires\":\"hidmaestro>=1.7\"") != std::string::npos);
        EXPECT(types[4].find("\"touchpad\":{\"supported\":true,\"modes\":[\"ds4\"]}") !=
               std::string::npos);
        EXPECT(types[4].find("\"hapticAudio\":{\"supported\":true}") != std::string::npos);
        EXPECT(types[4].find(
                   "\"extendedButtons\":{\"supported\":true,\"buttons\":[\"rightPaddle1\","
                   "\"leftPaddle1\",\"rightPaddle2\",\"leftPaddle2\"]}") != std::string::npos);
        EXPECT(types[4].find("\"emulates\":{\"sdlType\":\"ps5\",\"usb\":[\"054c:0df2\"]}") !=
               std::string::npos);
    }

    // hostFeatures: pure capability data + machine-readable mode slugs.
    EXPECT(json.find("\"hostFeatures\":{\"mouseControl\":{\"supported\":true") !=
           std::string::npos);
    EXPECT(json.find("\"modes\":[\"off\",\"ds4\",\"mouse\"]") != std::string::npos);
    // rumble (RECEIVE) and keyboardControl (SEND) are explicit host features now.
    EXPECT(json.find("\"rumble\":{\"supported\":true}") != std::string::npos);
    EXPECT(json.find("\"keyboardControl\":{\"supported\":false}") != std::string::npos);
}

static void test_catalogJson_inertBackend() {
    TEST("buildCatalogJson: a backend that offers nothing emits an empty type list");
    CatalogBackendTraits traits; // all false, no offers
    const std::string enJson = readFileAll(langPath("en"));
    std::string json = buildCatalogJson("en", enJson, enJson, "1.6.0", traits, bundledDb());
    EXPECT(json.find("\"mouseControl\":{\"supported\":false") != std::string::npos);
    // An inert backend returns no rumble either (RECEIVE host feature gated off).
    EXPECT(json.find("\"rumble\":{\"supported\":false}") != std::string::npos);
    // No offered identities â†’ no pads to emulate advertised (never a fiction).
    std::vector<long> ids;
    auto types = controllerTypeElems(json, ids);
    EXPECT_EQ(types.size(), size_t{0});
    EXPECT(json.find("\"controllerTypes\":[]") != std::string::npos);
    EXPECT(json.find("\"keyboardControl\":{\"supported\":false}") != std::string::npos);
    // No offered types â†’ no emulates hints anywhere (rides only offered types).
    EXPECT(json.find("\"emulates\"") == std::string::npos);
}

static void test_hostBlock_liveBackend() {
    TEST("buildHostBlockJson: live backend: supported features are also available");
    CatalogBackendTraits traits;
    traits.mouseControlSupported = true;
    traits.rumbleSupported = true;
    const std::string json = buildHostBlockJson(traits, /*backendAvailable=*/true);
    EXPECT(json.find("\"catalog\":{\"supported\":true}") != std::string::npos);
    EXPECT(json.find("\"mouseControl\":{\"supported\":true,\"available\":true}") !=
           std::string::npos);
    EXPECT(json.find("\"rumble\":{\"supported\":true,\"available\":true}") != std::string::npos);
    // keyboardControl carries no runtime backend, so no available field, supported only.
    EXPECT(json.find("\"keyboardControl\":{\"supported\":false}") != std::string::npos);
}

static void test_hostBlock_supportedButDown() {
    TEST("buildHostBlockJson: OS pointer (SendInput) stays available when gamepad bus is down");
    CatalogBackendTraits winTraits;
    winTraits.mouseControlSupported = true;
    winTraits.mouseControlRequiresBus = false;
    winTraits.rumbleSupported = true;
    const std::string winJson = buildHostBlockJson(winTraits, /*backendAvailable=*/false);
    EXPECT(winJson.find("\"mouseControl\":{\"supported\":true,\"available\":true}") !=
           std::string::npos);
    EXPECT(winJson.find("\"rumble\":{\"supported\":true,\"available\":false}") !=
           std::string::npos);
    EXPECT(winJson.find("\"catalog\":{\"supported\":true}") != std::string::npos);

    TEST("buildHostBlockJson: bus-coupled pointer (uinput) tracks gamepad bus availability");
    CatalogBackendTraits linuxTraits;
    linuxTraits.mouseControlSupported = true;
    linuxTraits.mouseControlRequiresBus = true;
    linuxTraits.rumbleSupported = true;
    const std::string linuxDown = buildHostBlockJson(linuxTraits, /*backendAvailable=*/false);
    EXPECT(linuxDown.find("\"mouseControl\":{\"supported\":true,\"available\":false}") !=
           std::string::npos);
    const std::string linuxUp = buildHostBlockJson(linuxTraits, /*backendAvailable=*/true);
    EXPECT(linuxUp.find("\"mouseControl\":{\"supported\":true,\"available\":true}") !=
           std::string::npos);

    TEST("buildHostBlockJson: allowMouseControl=false marks mouse unavailable");
    const std::string disabled =
        buildHostBlockJson(winTraits, /*backendAvailable=*/true, /*allowMouseControl=*/false);
    EXPECT(disabled.find("\"mouseControl\":{\"supported\":true,\"available\":false}") !=
           std::string::npos);
    EXPECT(disabled.find("\"rumble\":{\"supported\":true,\"available\":true}") !=
           std::string::npos);
}

static void test_hostBlock_screenAndSound() {
    TEST("buildHostBlockJson: screen and sound come from the media support, off until allowed");
    const CatalogBackendTraits traits;
    const HostMediaSupport full{true, true, true, true};
    const auto has = [](const std::string& json, const char* text) {
        return json.find(text) != std::string::npos;
    };
    const std::string on = buildHostBlockJson(traits, false, true, full, /*allowScreen=*/true);
    EXPECT(has(on, "\"screen\":{\"supported\":true,\"available\":true}"));
    EXPECT(has(on, "\"sound\":{\"supported\":true,\"available\":true}"));
    const std::string off = buildHostBlockJson(traits, false, true, full, /*allowScreen=*/false);
    EXPECT(has(off, "\"screen\":{\"supported\":true,\"available\":false}"));
    EXPECT(has(off, "\"sound\":{\"supported\":true,\"available\":false}"));

    TEST("buildHostBlockJson: an encoder that is down marks the screen alone unavailable");
    const std::string down =
        buildHostBlockJson(traits, false, true, HostMediaSupport{true, false, true, true}, true);
    EXPECT(has(down, "\"screen\":{\"supported\":true,\"available\":false}"));
    EXPECT(has(down, "\"sound\":{\"supported\":true,\"available\":true}"));

    TEST("buildHostBlockJson: a build without them says neither is supported");
    const std::string none = buildHostBlockJson(traits, true, true, HostMediaSupport{}, true);
    EXPECT(has(none, "\"screen\":{\"supported\":false,\"available\":false}"));
    EXPECT(has(none, "\"sound\":{\"supported\":false,\"available\":false}"));

    TEST("buildCatalogJson: hostFeatures carries screen and sound as static facts");
    const std::string catalog = buildCatalogJson("en", "", "", "1.6.0", traits, bundledDb(), full);
    EXPECT(has(catalog, "\"screen\":{\"supported\":true},\"sound\":{\"supported\":true}}"));
}

static void test_hostBlock_inertBackend() {
    TEST("buildHostBlockJson: inert backend: nothing supported, catalog still present");
    CatalogBackendTraits traits; // all false
    const std::string json = buildHostBlockJson(traits, /*backendAvailable=*/false);
    EXPECT(json.find("\"mouseControl\":{\"supported\":false,\"available\":false}") !=
           std::string::npos);
    EXPECT(json.find("\"rumble\":{\"supported\":false,\"available\":false}") != std::string::npos);
    EXPECT(json.find("\"keyboardControl\":{\"supported\":false}") != std::string::npos);
    EXPECT(json.find("\"catalog\":{\"supported\":true}") != std::string::npos);
}

static void test_catalogString_fallbackChain() {
    TEST("catalogString: locale â†’ en â†’ key marker");
    const std::string lang = R"({"catalog.type.ds4.name":"DualShock 4 Ã¼bersetzt"})";
    const std::string en = R"({"catalog.type.ds4.name":"DualShock 4","only.en":"English"})";
    EXPECT_EQ(catalogString(lang, en, "catalog.type.ds4.name"),
              std::string("DualShock 4 Ã¼bersetzt"));
    EXPECT_EQ(catalogString(lang, en, "only.en"), std::string("English"));
    EXPECT_EQ(catalogString(lang, en, "missing.key"), std::string("missing.key"));
}

static void test_resolveLocale_malformedHeaders() {
    TEST("resolveCatalogLocale: malformed Accept-Language degrades, never throws");
    EXPECT_EQ(resolveCatalogLocale(",,,"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale(";q=0.5"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("   "), std::string("en"));
    // Garbage q-value parses as 0 but the tag itself still matches.
    EXPECT_EQ(resolveCatalogLocale("de;q=notanumber"), std::string("de"));
    // RFC 9110: explicit q=0 excludes the tag; NaN/malformed q never breaks sort; non-q params
    // ignored.
    EXPECT_EQ(resolveCatalogLocale("fr;q=0, de;q=0.8"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("fr;q=0"), std::string("en"));
    EXPECT_EQ(resolveCatalogLocale("fr;q=nan, de;q=0.5"), std::string("de"));
    EXPECT_EQ(resolveCatalogLocale("de;fooq=0.1, fr;q=0.5"), std::string("de"));
    // Whitespace-padded tags are trimmed; q ordering still applies.
    EXPECT_EQ(resolveCatalogLocale("  de-DE  ;  q=0.9  ,fr"), std::string("fr"));
}

static void test_catalogJson_escapesLocalizedStrings() {
    TEST("buildCatalogJson: quotes/backslashes in lang strings stay valid JSON");
    // Lang value decodes to D"S\4; the builder must re-escape it on output.
    // Ordinary escaped literals, hoisted: raw strings containing \" break
    // MSVC's traditional preprocessor when stringized in macro args.
    const std::string lang = "{\"catalog.type.ds4.name\":\"D\\\"S\\\\4\"}";
    const std::string needle = "\"name\":\"D\\\"S\\\\4\"";
    CatalogBackendTraits traits;
    traits.offersDS4 = true; // ds4 must be emitted to check its escaped name
    std::string json = buildCatalogJson("en", lang, lang, "1.6.0", traits, bundledDb());
    EXPECT(json.find(needle) != std::string::npos);
}

static void test_imageSlugs_matchCatalogIds() {
    TEST("catalogImageSlugs: slug order matches catalog ids (image route contract)");
    const auto& slugs = catalogImageSlugs();
    EXPECT_EQ(slugs.size(), size_t{5});
    if (slugs.size() == 5) {
        EXPECT_EQ(slugs[0], std::string("xbox360"));       // id 0
        EXPECT_EQ(slugs[1], std::string("ds4"));           // id 1
        EXPECT_EQ(slugs[2], std::string("dualsense"));     // id 2
        EXPECT_EQ(slugs[3], std::string("switchpro"));     // id 3
        EXPECT_EQ(slugs[4], std::string("dualsenseedge")); // id 4
    }
}

// Artwork half of the completeness gate. Two consumers, two coloring contracts:
// img/catalog is served to clients that tint it, img/icons is <img>-embedded here.
static void test_artworkCompletenessGate() {
    TEST("art gate: every controller type has catalog art and a dashboard icon");
    const auto& slugs = catalogImageSlugs();
    for (uint8_t type = 0; type < CONTROLLER_TYPE_COUNT; ++type) {
        const std::string slug = controllerTypeCatalogSlug(type);
        if (std::find(slugs.begin(), slugs.end(), slug) == slugs.end()) {
            g_fail++;
            std::cerr << "  FAIL [art gate] type " << int(type) << " (" << controllerTypeName(type)
                      << ") maps to slug \"" << slug << "\" absent from catalogImageSlugs()\n";
            continue;
        }
        const std::string art = std::string(WEB_IMG_CATALOG_DIR) + "/" + slug + ".svg";
        if (readFileAll(art).empty()) {
            g_fail++;
            std::cerr << "  FAIL [art gate] type " << int(type) << " (" << controllerTypeName(type)
                      << ") missing catalog artwork: " << art << "\n";
        } else {
            g_pass++;
        }

        const std::string icon = std::string(WEB_IMG_ICONS_DIR) + "/ctrl-" + slug + ".svg";
        const std::string iconSvg = readFileAll(icon);
        if (iconSvg.empty()) {
            g_fail++;
            std::cerr << "  FAIL [art gate] type " << int(type) << " (" << controllerTypeName(type)
                      << ") missing dashboard icon: " << icon << "\n";
        } else if (iconSvg.find("=\"currentColor\"") != std::string::npos) {
            // An <img>-embedded SVG cannot inherit page color, so it would render black.
            g_fail++;
            std::cerr << "  FAIL [art gate] dashboard icon paints with currentColor: " << icon
                      << "\n";
        } else {
            g_pass++;
        }
    }
    // Unclaimed art is dead weight: the image route serves strictly from this list.
    for (const auto& slug : slugs) {
        bool claimed = false;
        for (uint8_t type = 0; type < CONTROLLER_TYPE_COUNT; ++type) {
            if (slug == controllerTypeCatalogSlug(type)) claimed = true;
        }
        if (!claimed) {
            g_fail++;
            std::cerr << "  FAIL [art gate] slug \"" << slug
                      << "\" claimed by no controller type\n";
        } else {
            g_pass++;
        }
    }
}

static void test_emulatesNotLocalized() {
    TEST("buildCatalogJson: emulates hints are protocol constants, identical across locales");
    CatalogBackendTraits traits;
    traits.offersXbox = true;
    traits.offersDS4 = true;
    traits.offersDualSense = true;
    traits.offersSwitchPro = true;
    traits.offersDualSenseEdge = true;
    const std::string enJson = readFileAll(langPath("en"));
    const std::string needles[] = {
        "\"emulates\":{\"sdlType\":\"xbox360\",\"usb\":[\"045e:028e\"]}",
        "\"emulates\":{\"sdlType\":\"ps4\",\"usb\":[\"054c:05c4\",\"054c:09cc\"]}",
        "\"emulates\":{\"sdlType\":\"ps5\",\"usb\":[\"054c:0ce6\"]}",
        "\"emulates\":{\"sdlType\":\"switchpro\",\"usb\":[\"057e:2009\"]}",
        "\"emulates\":{\"sdlType\":\"ps5\",\"usb\":[\"054c:0df2\"]}",
    };
    for (const auto& locale : catalogLocales()) {
        const std::string langJson = readFileAll(langPath(locale));
        const std::string json =
            buildCatalogJson(locale, langJson, enJson, "1.6.0", traits, bundledDb());
        for (const auto& needle : needles) EXPECT(json.find(needle) != std::string::npos);
    }
}

static size_t countOccurrences(const std::string& haystack, const std::string& needle) {
    size_t n = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size())) {
        n++;
    }
    return n;
}

static void test_audioFeatureSlugsNotLocalized() {
    TEST("buildCatalogJson: mic/speaker are protocol constants, identical across all six locales");
    // Feature slugs are never translated (contract.md localization boundary),
    // so the audio pair must render byte-identically in every locale file the
    // server ships. The completeness gate below covers the localized TYPE
    // strings; this covers the machine-readable half.
    EXPECT_EQ(catalogLocales().size(), size_t{6});
    CatalogBackendTraits traits;
    traits.offersDS4 = true;
    traits.offersDualSense = true;
    traits.ds4MicSupported = true;
    traits.ds4SpeakerSupported = true;
    traits.dualsenseMicSupported = true;
    traits.dualsenseSpeakerSupported = true;

    const std::string enJson = readFileAll(langPath("en"));
    for (const auto& locale : catalogLocales()) {
        const std::string langJson = readFileAll(langPath(locale));
        EXPECT(!langJson.empty());
        const std::string json =
            buildCatalogJson(locale, langJson, enJson, "1.6.0", traits, bundledDb());
        // Both offered types carry both features, in every locale.
        EXPECT_EQ(countOccurrences(json, "\"mic\":{\"supported\":true}"), size_t{2});
        EXPECT_EQ(countOccurrences(json, "\"speaker\":{\"supported\":true}"), size_t{2});
    }

    // A backend without the composite personas advertises neither, so a client
    // reading the catalog never offers audio the host cannot materialize.
    CatalogBackendTraits inert;
    inert.offersDS4 = true;
    inert.offersDualSense = true;
    const std::string plain = buildCatalogJson("en", enJson, enJson, "1.6.0", inert, bundledDb());
    EXPECT_EQ(countOccurrences(plain, "\"mic\":{\"supported\":false}"), size_t{2});
    EXPECT_EQ(countOccurrences(plain, "\"speaker\":{\"supported\":false}"), size_t{2});
    EXPECT_EQ(countOccurrences(plain, "\"mic\":{\"supported\":true}"), size_t{0});
}

// The lists the catalog served before the database existed, the ones a client
// already matches against. Generated from the records, they must not move.
struct EmulatesLiteral {
    const char* slug;
    std::vector<std::string> usb;
};

static const std::vector<EmulatesLiteral>& emulatesLiterals() {
    static const std::vector<EmulatesLiteral> literals = {
        {"xbox360", {"045e:028e"}},       {"ds4", {"054c:05c4", "054c:09cc"}},
        {"dualsense", {"054c:0ce6"}},     {"switchpro", {"057e:2009"}},
        {"dualsenseedge", {"054c:0df2"}},
    };
    return literals;
}

static std::string emulatesRecord(const std::string& id, const std::string& family,
                                  const std::string& usbId) {
    return R"({"schema":1,"id":")" + id + R"(","requires":{"families":[")" + family +
           R"("],"ops":[]},"identity":{"usb":[")" + usbId +
           R"("],"bluetooth":[]},"input":{"protocol":{"ref":")" + family +
           R"("}},"output":{},"expect":{},"support":{"verification":{"state":"verified"}}})";
}

static ControllerDb emulatesDb(const std::vector<std::string>& records) {
    std::string text = R"({"schema":1,"dbVersion":9,"records":[)";
    for (size_t i = 0; i < records.size(); i++) text += (i == 0 ? "" : ",") + records[i];
    text += "]}";
    ControllerDb db;
    parseControllerDb(text, db);
    return db;
}

static void test_emulatesUsb_fromRecords() {
    TEST("emulates.usb from the bundled records equals the lists the catalog always served");
    for (const EmulatesLiteral& literal : emulatesLiterals()) {
        EXPECT(catalogEmulatedUsb(literal.slug, bundledDb()) == literal.usb);
    }

    TEST("emulates.usb in the catalog body, from the bundled records, byte for byte");
    CatalogBackendTraits traits;
    traits.offersXbox = traits.offersDS4 = traits.offersDualSense = traits.offersSwitchPro =
        traits.offersDualSenseEdge = true;
    const std::string json = buildCatalogJson("en", "", "", "1.6.0", traits, bundledDb());
    for (const EmulatesLiteral& literal : emulatesLiterals()) {
        std::string list;
        for (const std::string& id : literal.usb) list += (list.empty() ? "\"" : ",\"") + id + "\"";
        EXPECT(json.find("\"usb\":[" + list + "]") != std::string::npos);
    }

    TEST("a type whose twin family carries none of its ids has an empty list");
    const ControllerDb withoutV2 =
        emulatesDb({emulatesRecord("ds4-v1", "dualshock4", "054c:05c4")});
    EXPECT(catalogEmulatedUsb("ds4", withoutV2) == std::vector<std::string>{"054c:05c4"});
    EXPECT(catalogEmulatedUsb("dualsense", withoutV2).empty());

    TEST("a record of another family carrying a type's id does not put it in the list");
    const ControllerDb wrongFamily = emulatesDb({emulatesRecord("hid-pad", "hid", "054c:0ce6")});
    EXPECT(catalogEmulatedUsb("dualsense", wrongFamily).empty());

    TEST("an id only an inert record carries stays listed: the build's own row is in force");
    const ControllerDb inert =
        emulatesDb({emulatesRecord("ds5-next", "futureFamily", "054c:0ce6")});
    EXPECT(catalogEmulatedUsb("dualsense", inert) == std::vector<std::string>{"054c:0ce6"});

    TEST("a usable record of another family beside an inert one still drops the id");
    const ControllerDb both = emulatesDb({emulatesRecord("ds5-next", "futureFamily", "054c:0ce6"),
                                          emulatesRecord("hid-pad", "hid", "054c:0ce6")});
    EXPECT(catalogEmulatedUsb("dualsense", both).empty());

    TEST("a record of the twin family never widens a list past the type's own ids");
    const ControllerDb wider = emulatesDb({emulatesRecord("ds5", "dualsense", "054c:0ce6"),
                                           emulatesRecord("clone", "dualsense", "1234:0ce6")});
    EXPECT(catalogEmulatedUsb("dualsense", wider) == std::vector<std::string>{"054c:0ce6"});
    EXPECT(catalogEmulatedUsb("dualsenseedge", wider).empty());

    TEST("an unknown slug has no list");
    EXPECT(catalogEmulatedUsb("gamecube", bundledDb()).empty());
}

static void test_emulatesOnlyOnOfferedTypes() {
    TEST("buildCatalogJson: emulates rides only offered types (ds4-only backend)");
    CatalogBackendTraits traits; // machid/none-like: ds4 only
    traits.offersDS4 = true;
    traits.ds4TouchpadSupported = true;
    const std::string enJson = readFileAll(langPath("en"));
    const std::string json = buildCatalogJson("en", enJson, enJson, "1.6.0", traits, bundledDb());
    EXPECT(json.find("\"emulates\":{\"sdlType\":\"ps4\",\"usb\":[\"054c:05c4\",\"054c:09cc\"]}") !=
           std::string::npos);
    EXPECT(json.find("\"sdlType\":\"xbox360\"") == std::string::npos);
    EXPECT(json.find("\"sdlType\":\"ps5\"") == std::string::npos);
    EXPECT(json.find("\"sdlType\":\"switchpro\"") == std::string::npos);
}

static void test_catalogJson_goldenShape_uinput() {
    TEST("buildCatalogJson: uinput all-five golden shape (empty lang = deterministic body)");
    // The real uinput trait set (routes_common.cpp): all four identities, ds4-like
    // motion/touchpad/lightbar, host mouse + rumble, no motion requires code.
    CatalogBackendTraits traits;
    traits.ds4MotionSupported = true;
    traits.ds4TouchpadSupported = true;
    traits.ds4LightbarSupported = true;
    traits.dualsenseMotionSupported = true;
    traits.dualsenseTouchpadSupported = true;
    traits.dualsenseLightbarSupported = true;
    traits.switchProMotionSupported = true;
    traits.switchProExtButtons = EXT_BUTTON_MISC1;
    traits.dualsenseEdgeMotionSupported = true;
    traits.dualsenseEdgeTouchpadSupported = true;
    traits.dualsenseEdgeExtButtons = EDGE_PADDLES;
    traits.mouseControlSupported = true;
    traits.rumbleSupported = true;
    traits.offersXbox = true;
    traits.offersDS4 = true;
    traits.offersDualSense = true;
    traits.offersSwitchPro = true;
    traits.offersDualSenseEdge = true;
    // Empty lang â†’ name/shortName/description resolve to their key markers, so the
    // whole body is deterministic and the full structure (order, ids, slugs, features,
    // emulates, hostFeatures) is pinned without coupling to localized copy.
    const std::string golden =
        R"({"locale":"en","protocolVersion":8,"serverVersion":"1.6.0","catalogVersion":2,"controllerTypes":[)"
        R"({"id":0,"slug":"xbox360","name":"catalog.type.xbox360.name","shortName":"catalog.type.xbox360.shortName","description":"catalog.type.xbox360.description","image":{"href":"/api/catalog/images/xbox360","etag":"\"1.6.0\""},"features":{"rumble":{"supported":true},"analogTriggers":{"supported":true},"motion":{"supported":false},"lightbar":{"supported":false},"touchpad":{"supported":false},"triggerEffects":{"supported":false},"playerLeds":{"supported":false},"mic":{"supported":false},"speaker":{"supported":false},"hapticAudio":{"supported":false},"extendedButtons":{"supported":false}},"emulates":{"sdlType":"xbox360","usb":["045e:028e"]}},)"
        R"({"id":1,"slug":"ds4","name":"catalog.type.ds4.name","shortName":"catalog.type.ds4.shortName","description":"catalog.type.ds4.description","image":{"href":"/api/catalog/images/ds4","etag":"\"1.6.0\""},"features":{"rumble":{"supported":true},"analogTriggers":{"supported":true},"motion":{"supported":true},"lightbar":{"supported":true},"touchpad":{"supported":true,"modes":["ds4"]},"triggerEffects":{"supported":false},"playerLeds":{"supported":false},"mic":{"supported":false},"speaker":{"supported":false},"hapticAudio":{"supported":false},"extendedButtons":{"supported":false}},"emulates":{"sdlType":"ps4","usb":["054c:05c4","054c:09cc"]}},)"
        R"({"id":2,"slug":"dualsense","name":"catalog.type.dualsense.name","shortName":"catalog.type.dualsense.shortName","description":"catalog.type.dualsense.description","image":{"href":"/api/catalog/images/dualsense","etag":"\"1.6.0\""},"features":{"rumble":{"supported":true},"analogTriggers":{"supported":true},"motion":{"supported":true},"lightbar":{"supported":true},"touchpad":{"supported":true,"modes":["ds4"]},"triggerEffects":{"supported":false},"playerLeds":{"supported":false},"mic":{"supported":false},"speaker":{"supported":false},"hapticAudio":{"supported":false},"extendedButtons":{"supported":false}},"emulates":{"sdlType":"ps5","usb":["054c:0ce6"]}},)"
        R"({"id":3,"slug":"switchpro","name":"catalog.type.switchpro.name","shortName":"catalog.type.switchpro.shortName","description":"catalog.type.switchpro.description","image":{"href":"/api/catalog/images/switchpro","etag":"\"1.6.0\""},"features":{"rumble":{"supported":true},"analogTriggers":{"supported":false},"motion":{"supported":true},"lightbar":{"supported":false},"touchpad":{"supported":false},"triggerEffects":{"supported":false},"playerLeds":{"supported":false},"mic":{"supported":false},"speaker":{"supported":false},"hapticAudio":{"supported":false},"extendedButtons":{"supported":true,"buttons":["misc1"]}},"emulates":{"sdlType":"switchpro","usb":["057e:2009"]}},)"
        R"({"id":4,"slug":"dualsenseedge","name":"catalog.type.dualsenseedge.name","shortName":"catalog.type.dualsenseedge.shortName","description":"catalog.type.dualsenseedge.description","image":{"href":"/api/catalog/images/dualsenseedge","etag":"\"1.6.0\""},"features":{"rumble":{"supported":true},"analogTriggers":{"supported":true},"motion":{"supported":true},"lightbar":{"supported":false},"touchpad":{"supported":true,"modes":["ds4"]},"triggerEffects":{"supported":false},"playerLeds":{"supported":false},"mic":{"supported":false},"speaker":{"supported":false},"hapticAudio":{"supported":false},"extendedButtons":{"supported":true,"buttons":["rightPaddle1","leftPaddle1","rightPaddle2","leftPaddle2"]}},"emulates":{"sdlType":"ps5","usb":["054c:0df2"]}}],)"
        R"("hostFeatures":{"mouseControl":{"supported":true,"modes":["off","ds4","mouse"]},"keyboardControl":{"supported":false},"rumble":{"supported":true},"screen":{"supported":false},"sound":{"supported":false}}})";
    const std::string json = buildCatalogJson("en", "", "", "1.6.0", traits, bundledDb());
    EXPECT_EQ(json, golden);
}

static void test_extendedButtons_listsTheSlugsATypeRenders() {
    TEST(
        "buildCatalogJson: extendedButtons lists a type's slugs in bit order, none is unsupported");
    CatalogBackendTraits traits;
    traits.offersXbox = true;
    traits.offersSwitchPro = true;
    traits.switchProExtButtons = EXT_BUTTON_MISC1 | EXT_BUTTON_RIGHT_PADDLE1;
    Json catalog;
    EXPECT(jsonParse(buildCatalogJson("en", "", "", "1.6.0", traits, bundledDb()), catalog));
    const Json& types = catalog["controllerTypes"];
    EXPECT_EQ(types.size(), size_t{2});
    if (types.size() == 2) {
        const Json& none = types[0]["features"]["extendedButtons"];
        EXPECT(none == Json::parse(R"({"supported":false})"));
        const Json& some = types[1]["features"]["extendedButtons"];
        EXPECT(some == Json::parse(R"({"supported":true,"buttons":["rightPaddle1","misc1"]})"));
    }
}

static void test_dualSenseEdgeIsNeverTheDefault() {
    TEST("buildCatalogJson: the DualSense Edge is listed after every other type, so never first");
    CatalogBackendTraits traits;
    traits.offersXbox = true;
    traits.offersDS4 = true;
    traits.offersDualSense = true;
    traits.offersSwitchPro = true;
    traits.offersDualSenseEdge = true;
    std::vector<long> ids;
    const std::string json = buildCatalogJson("en", "", "", "1.6.0", traits, bundledDb());
    EXPECT_EQ(controllerTypeElems(json, ids).size(), size_t{5});
    if (!ids.empty()) EXPECT_EQ(ids.back(), static_cast<long>(CONTROLLER_TYPE_DUALSENSE_EDGE));
}

static void test_stringKeysCoverEveryType() {
    TEST("catalogStringKeys: every catalog type has its name, shortName and description");
    const auto& keys = catalogStringKeys();
    for (const auto& slug : catalogImageSlugs()) {
        for (const char* field : {"name", "shortName", "description"}) {
            const std::string key = "catalog.type." + slug + "." + field;
            EXPECT(std::find(keys.begin(), keys.end(), key) != keys.end());
        }
    }
    // And the one word among the screen's apps; product names are never translated.
    EXPECT(std::find(keys.begin(), keys.end(), "catalog.app.desktop.name") != keys.end());
    EXPECT_EQ(keys.size(), catalogImageSlugs().size() * 3 + 1);
}

static void test_catalogVersion_present() {
    TEST("buildCatalogJson: catalogVersion (schema version) is emitted for any backend");
    const std::string enJson = readFileAll(langPath("en"));
    CatalogBackendTraits full;
    full.offersXbox = true;
    full.offersDS4 = true;
    full.offersDualSense = true;
    full.offersSwitchPro = true;
    EXPECT(buildCatalogJson("en", enJson, enJson, "1.6.0", full, bundledDb())
               .find("\"catalogVersion\":2") != std::string::npos);
    // Present even when the backend offers nothing: it versions the schema, not the offering.
    CatalogBackendTraits inert;
    EXPECT(buildCatalogJson("en", enJson, enJson, "1.6.0", inert, bundledDb())
               .find("\"catalogVersion\":2") != std::string::npos);
}

// CI completeness gate: every controller-TYPE string present in all supported
// locales. Feature slugs/modes/requires codes are NOT in the lang files; they
// are protocol constants and the structure test above pins them literal.
static void test_localeCompletenessGate() {
    TEST("locale gate: every catalog string resolves in every supported locale");
    for (const auto& locale : catalogLocales()) {
        const std::string content = readFileAll(langPath(locale));
        if (content.empty()) {
            g_fail++;
            std::cerr << "  FAIL [locale gate] missing lang file: " << langPath(locale) << "\n";
            continue;
        }
        for (const auto& key : catalogStringKeys()) {
            // catalogString falls back to the KEY ITSELF when missing; assert
            // the locale file resolves it directly (no en fallback allowed).
            const std::string v = catalogString(content, "", key);
            if (v == key) {
                g_fail++;
                std::cerr << "  FAIL [locale gate] " << locale << " missing \"" << key << "\"\n";
            } else {
                g_pass++;
            }
        }
    }
}

static void test_catalogJson_hidmaestroNotShadowedByVigem() {
    TEST("buildCatalogJson: available HIDMaestro DS4 capabilities are not shadowed by ViGEm");
    const std::string enJson = readFileAll(langPath("en"));
    for (const bool vigemAvail : {false, true}) {
        const CatalogBackendTraits traits = deriveCatalogTraits({
            {"vigem", vigemAvail, vigemAvail ? "" : "DRIVER_MISSING"},
            {"hidmaestro", true, ""},
        });
        const std::string json =
            buildCatalogJson("en", enJson, enJson, "2.5.0", traits, bundledDb());
        std::vector<long> ids;
        const auto types = controllerTypeElems(json, ids);
        EXPECT(types.size() >= 2);
        if (types.size() >= 2) {
            EXPECT(types[1].find("\"slug\":\"ds4\"") != std::string::npos);
            EXPECT(types[1].find("\"mic\":{\"supported\":true}") != std::string::npos);
            EXPECT(types[1].find("\"speaker\":{\"supported\":true}") != std::string::npos);
            EXPECT(types[1].find("\"requires\":\"vigembus>=1.17\"") == std::string::npos);
            EXPECT(types[1].find("\"requires\":\"hidmaestro>=1.7\"") != std::string::npos);
        }
    }
}

static void test_localizedCatalogsRenderLocalizedNames() {
    TEST("locale gate: non-English catalogs serve non-marker strings");
    const std::string enJson = readFileAll(langPath("en"));
    CatalogBackendTraits traits;
    for (const auto& locale : catalogLocales()) {
        const std::string langJson = readFileAll(langPath(locale));
        std::string json = buildCatalogJson(locale, langJson, enJson, "1.6.0", traits, bundledDb());
        EXPECT(json.find("\"locale\":\"" + locale + "\"") != std::string::npos);
        // The missing-string marker is the raw key; it must never surface.
        EXPECT(json.find("catalog.type.xbox360.name\"") == std::string::npos ||
               json.find("\"name\":\"catalog.type.") == std::string::npos);
    }
}

static void test_hostBlock_d95ScreenAndSoundCapabilities() {
    TEST("buildHostBlockJson: D-95 host.screen and host.sound capabilities emit strategy metadata "
         "and privacy-safe display labels only (never friendlyName)");
    CatalogBackendTraits traits;
    const HostMediaSupport full{true, true, true, true};
    HostMediaCapabilities caps;
    caps.screen.strategyConfigured = screen::DisplayStrategy::Auto;
    caps.screen.strategyActive = screen::DisplayStrategy::VirtualDriverEncode;
    caps.screen.strategies[0] = {"auto", true, true, screen::StrategyReason::None};
    caps.screen.strategies[1] = {"virtual_driver_encode", true, true, screen::StrategyReason::None};
    caps.screen.strategies[2] = {"virtual_capture", true, true, screen::StrategyReason::None};
    caps.screen.strategies[3] = {"physical_mirror", true, true, screen::StrategyReason::None};
    caps.screen.virtualDisplayDriver.id = screen::VirtualDisplayDriverId::Satellite;
    caps.screen.virtualDisplayDriver.installed = true;
    caps.screen.virtualDisplayDriver.version = "1.0.0";
    caps.screen.virtualDisplayDriver.bundledVersion = "1.0.0";
    caps.screen.virtualDisplayDriver.versionState = screen::DriverVersionState::Current;
    caps.screen.virtualDisplayDriver.inDriverEncode = true;
    caps.screen.virtualDisplayDriver.maxRefreshHz = 1000;
    caps.screen.hdr10Supported = true;
    caps.screen.blankPhysicalSupported = true;
    caps.screen.matchClientMode = true;
    caps.screen.refreshMultiplier = screen::RefreshMultiplier::X2;
    caps.screen.hdrMode = screen::HdrMode::Auto;
    caps.screen.displays.push_back(screen::DisplayDescriptor{
        "disp-1", "Display 1", "CANARY-PRIVATE-MONITOR-NAME", 2560, 1440, 144, true, true, false});
    caps.screen.encoders.push_back(
        screen::HostEncoder{screen::VideoCodec::Hevc, 8192, 8192, true, true});
    caps.screen.encoders.push_back(
        screen::HostEncoder{screen::VideoCodec::Av1, 7680, 4320, true, false});
    caps.screen.virtualDisplayMaxWidth = 7680;
    caps.screen.virtualDisplayMaxHeight = 4320;
    caps.screen.virtualDisplayMaxRefreshHz = 240;
    caps.screen.physicalMaxRefreshHz = 144;
    caps.screen.liveReconfigureSupported = true;
    caps.sound.strategyConfigured = screen::SoundStrategy::Auto;
    caps.sound.strategyActive = screen::SoundStrategy::VirtualSink;
    caps.sound.strategies[0] = {"auto", true, true, screen::StrategyReason::None};
    caps.sound.strategies[1] = {"virtual_sink", true, true, screen::StrategyReason::None};
    caps.sound.strategies[2] = {"loopback_shared", true, true, screen::StrategyReason::None};
    caps.sound.periodMs = 5.0;

    const std::string json =
        buildHostBlockJson(traits, true, true, full, /*allowScreen=*/true, &caps);
    EXPECT(json.find("\"strategyActive\":\"virtual_driver_encode\"") != std::string::npos);
    EXPECT(json.find("\"hdr10Supported\":true") != std::string::npos);
    EXPECT(json.find("\"blankPhysicalSupported\":true") != std::string::npos);
    EXPECT(json.find("\"inDriverEncode\":true") != std::string::npos);
    EXPECT(json.find("\"label\":\"Display 1\"") != std::string::npos);
    EXPECT(json.find("CANARY-PRIVATE-MONITOR-NAME") == std::string::npos);
    EXPECT(json.find("friendlyName") == std::string::npos);
    EXPECT(json.find("\"codecs\":[\"hevc\",\"av1\"]") != std::string::npos);
    EXPECT(json.find("\"chroma444\":true") != std::string::npos);
    EXPECT(json.find("\"maxWidth\":8192") != std::string::npos);
    EXPECT(json.find("\"virtualDisplayMaxWidth\":7680") != std::string::npos);
    EXPECT(json.find("\"virtualDisplayMaxHeight\":4320") != std::string::npos);
    EXPECT(json.find("\"virtualDisplayMaxRefreshHz\":240") != std::string::npos);
    EXPECT(json.find("\"physicalMaxRefreshHz\":144") != std::string::npos);
    EXPECT(json.find("\"liveReconfigureSupported\":true") != std::string::npos);
    EXPECT(json.find("\"pacingModes\":[\"lowest_latency\",\"balanced\",\"smooth\"]") !=
           std::string::npos);
    EXPECT(json.find("\"strategyActive\":\"virtual_sink\"") != std::string::npos);
    EXPECT(json.find("\"periodMs\":5") != std::string::npos);
}

int main() {
    return satellite::test::runMain("catalog", [] {
        test_resolveLocale_exactMatch();
        test_resolveLocale_primarySubtag();
        test_resolveLocale_qValueOrdering();
        test_resolveLocale_fallbackEn();
        test_catalogETag_shape();
        test_emulatesUsb_fromRecords();
        test_catalogJson_structure();
        test_catalogJson_hidmaestroNotShadowedByVigem();
        test_catalogJson_inertBackend();
        test_hostBlock_liveBackend();
        test_hostBlock_supportedButDown();
        test_hostBlock_screenAndSound();
        test_hostBlock_d95ScreenAndSoundCapabilities();
        test_hostBlock_inertBackend();
        test_catalogString_fallbackChain();
        test_resolveLocale_malformedHeaders();
        test_catalogJson_escapesLocalizedStrings();
        test_imageSlugs_matchCatalogIds();
        test_artworkCompletenessGate();
        test_emulatesNotLocalized();
        test_audioFeatureSlugsNotLocalized();
        test_emulatesOnlyOnOfferedTypes();
        test_catalogJson_goldenShape_uinput();
        test_extendedButtons_listsTheSlugsATypeRenders();
        test_dualSenseEdgeIsNeverTheDefault();
        test_stringKeysCoverEveryType();
        test_catalogVersion_present();
        test_localeCompletenessGate();
        test_localizedCatalogsRenderLocalizedNames();
    });
}
