// SPDX-License-Identifier: LGPL-3.0-or-later

// core/backend_registry â€” the library-agnostic backend model the API
// advertises: identity + vendor + per-controller-type capability/latency data,
// the JSON builder joining static descriptors with probed availability, and
// the catalog-traits fold. Pure, so it tests without any platform probe.
#include "test_util.h"

#include "../src/core/backend_registry.h"
#include "../src/core/gamepad_backend.h"
#include "../src/core/json.h"
#include "../src/core/types.h"
#include "../src/platform/windows/driver_pins.h"

#include <string>

using namespace satellite;

static constexpr uint32_t EDGE_PADDLES = EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE1 |
                                         EXT_BUTTON_RIGHT_PADDLE2 | EXT_BUTTON_LEFT_PADDLE2;

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

static int countOccur(const std::string& hay, const std::string& needle) {
    int n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos;
         p = hay.find(needle, p + needle.size())) {
        ++n;
    }
    return n;
}

static LatencyTier tierFor(const BackendDescriptor* d, uint8_t type) {
    for (size_t i = 0; i < d->supportCount; ++i) {
        if (d->support[i].controllerType == type) {
            return tierForScore(estimateCost(d->support[i].facts).score);
        }
    }
    return LatencyTier::High;
}

static void test_latencyTier_names_and_ranks() {
    TEST("latencyTier name + rank ordinal");
    EXPECT_EQ(std::string(latencyTierName(LatencyTier::Lowest)), std::string("lowest"));
    EXPECT_EQ(std::string(latencyTierName(LatencyTier::Low)), std::string("low"));
    EXPECT_EQ(std::string(latencyTierName(LatencyTier::Medium)), std::string("medium"));
    EXPECT_EQ(std::string(latencyTierName(LatencyTier::High)), std::string("high"));
    EXPECT(latencyTierRank(LatencyTier::Lowest) < latencyTierRank(LatencyTier::Low));
    EXPECT(latencyTierRank(LatencyTier::Low) < latencyTierRank(LatencyTier::Medium));
}

static void test_descriptorById_known_and_unknown() {
    TEST("backendDescriptorById lookup");
    const BackendDescriptor* vigem = backendDescriptorById(BACKEND_ID_VIGEM);
    EXPECT(vigem != nullptr);
    EXPECT_EQ(std::string(vigem->vendor), std::string("Nefarius Software Solutions"));
    EXPECT(vigem->kernelMode);

    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(hm != nullptr);
    EXPECT(!hm->kernelMode);
    EXPECT_EQ(std::string(hm->displayName), std::string("HIDMaestro"));
    EXPECT_EQ(hm->supportCount, static_cast<size_t>(5));

    EXPECT(backendDescriptorById(BACKEND_ID_UINPUT) != nullptr);
    EXPECT(backendDescriptorById(BACKEND_ID_MAC_HID) != nullptr);
    EXPECT(backendDescriptorById(BACKEND_ID_NONE) != nullptr);
    EXPECT(backendDescriptorById("does-not-exist") == nullptr);
}

// The headline requirement: a client can tell "Xbox via vigem is faster than
// Xbox via hidmaestro" generically from the rank, without naming any library.
static void test_cross_backend_latency_is_comparable() {
    TEST("same controller type ranks lower-latency on the kernel backend");
    const BackendDescriptor* vigem = backendDescriptorById(BACKEND_ID_VIGEM);
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(vigem != nullptr && hm != nullptr);

    auto rankFor = [](const BackendDescriptor* d, uint8_t type) -> int {
        for (size_t i = 0; i < d->supportCount; ++i) {
            if (d->support[i].controllerType == type) return latencyTierRank(tierFor(d, type));
        }
        return -1;
    };

    EXPECT(rankFor(vigem, CONTROLLER_TYPE_XBOX) >= 0);
    EXPECT(rankFor(hm, CONTROLLER_TYPE_XBOX) >= 0);
    EXPECT(rankFor(vigem, CONTROLLER_TYPE_XBOX) < rankFor(hm, CONTROLLER_TYPE_XBOX));
    EXPECT(rankFor(vigem, CONTROLLER_TYPE_PLAYSTATION) < rankFor(hm, CONTROLLER_TYPE_PLAYSTATION));
}

static void test_hidmaestro_widens_the_windows_type_set() {
    TEST("hidmaestro supports the types vigem cannot materialize");
    const BackendDescriptor* vigem = backendDescriptorById(BACKEND_ID_VIGEM);
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(vigem != nullptr && hm != nullptr);

    auto supports = [](const BackendDescriptor* d, uint8_t type) {
        for (size_t i = 0; i < d->supportCount; ++i) {
            if (d->support[i].controllerType == type) return true;
        }
        return false;
    };

    EXPECT(!supports(vigem, CONTROLLER_TYPE_DUALSENSE));
    EXPECT(!supports(vigem, CONTROLLER_TYPE_SWITCHPRO));
    EXPECT(!supports(vigem, CONTROLLER_TYPE_DUALSENSE_EDGE));
    EXPECT(supports(hm, CONTROLLER_TYPE_XBOX));
    EXPECT(supports(hm, CONTROLLER_TYPE_PLAYSTATION));
    EXPECT(supports(hm, CONTROLLER_TYPE_DUALSENSE));
    EXPECT(supports(hm, CONTROLLER_TYPE_SWITCHPRO));
    EXPECT(supports(hm, CONTROLLER_TYPE_DUALSENSE_EDGE));
}

static void test_buildBackendsJson_available_backend() {
    TEST("buildBackendsJson â€” available backend serializes vendor + null error");
    std::vector<BackendRuntimeStatus> statuses = {{BACKEND_ID_VIGEM, true, ""}};
    std::string json = buildBackendsJson(statuses, true);
    EXPECT(contains(json, "\"id\":\"vigem\""));
    EXPECT(contains(json, "\"vendor\":\"Nefarius Software Solutions\""));
    EXPECT(contains(json, "\"available\":true"));
    EXPECT(contains(json, "\"errorCode\":null"));
    EXPECT(contains(json, "\"kernelMode\":true"));
    EXPECT(contains(json, "\"name\":\"xbox\""));
    EXPECT(contains(json, "\"latency\":\"lowest\""));
    EXPECT(contains(json, "\"latencyRank\":0"));
    EXPECT(contains(json, "\"motion\":true"));
    EXPECT(contains(json, "\"touchpad\":true"));
    EXPECT(contains(json, "\"lightbar\":true"));
}

static void test_buildBackendsJson_unavailable_backend() {
    TEST("buildBackendsJson â€” unavailable backend carries errorCode + tier");
    std::vector<BackendRuntimeStatus> statuses = {{BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"}};
    std::string json = buildBackendsJson(statuses, true);
    EXPECT(contains(json, "\"id\":\"hidmaestro\""));
    EXPECT(contains(json, "\"vendor\":\"hifihedgehog\""));
    EXPECT(contains(json, "\"available\":false"));
    EXPECT(contains(json, "\"errorCode\":\"DRIVER_MISSING\""));
    EXPECT(contains(json, "\"kernelMode\":false"));
    EXPECT(contains(json, "\"latency\":\"low\""));
    EXPECT(contains(json, "\"latencyRank\":1"));
    EXPECT(contains(json, "\"name\":\"dualsense\""));
    EXPECT(contains(json, "\"name\":\"switchpro\""));
}

static void test_buildBackendsJson_skips_unknown_ids() {
    TEST("buildBackendsJson â€” unknown ids dropped, not emitted");
    std::vector<BackendRuntimeStatus> statuses = {
        {"phantom-backend", true, ""},
        {BACKEND_ID_VIGEM, true, ""},
    };
    std::string json = buildBackendsJson(statuses, true);
    EXPECT(!contains(json, "phantom-backend"));
    EXPECT(contains(json, "\"id\":\"vigem\""));
    EXPECT(contains(json, "[{"));
    EXPECT(contains(json, "}]"));
    EXPECT_EQ(countOccur(json, "\"vendor\":"), 1);
}

static void test_buildBackendsJson_empty_and_multi() {
    TEST("buildBackendsJson â€” empty list and multi-backend ordering");
    EXPECT_EQ(buildBackendsJson({}, true), std::string("[]"));

    std::vector<BackendRuntimeStatus> statuses = {
        {BACKEND_ID_VIGEM, true, ""},
        {BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"},
    };
    std::string json = buildBackendsJson(statuses, true);
    EXPECT(json.find("vigem") < json.find("hidmaestro"));
}

static void test_deriveCatalogTraits_windows_union() {
    TEST("deriveCatalogTraits â€” vigem available, hidmaestro down: available vigem owns DS4");
    std::vector<BackendRuntimeStatus> statuses = {
        {BACKEND_ID_VIGEM, true, ""},
        {BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"},
    };
    CatalogBackendTraits t = deriveCatalogTraits(statuses);
    EXPECT(t.offersXbox);
    EXPECT(t.offersDS4);
    EXPECT(t.offersDualSense);
    EXPECT(t.offersSwitchPro);
    // Only ViGEm is available for DS4, so DS4 reflects ViGEm's traits.
    EXPECT(t.ds4MotionSupported);
    EXPECT_EQ(t.ds4MotionRequires, std::string("vigembus>=1.17"));
    EXPECT(t.ds4TouchpadSupported);
    EXPECT(t.ds4LightbarSupported);
    EXPECT(!t.ds4MicSupported);
    EXPECT(!t.ds4SpeakerSupported);
    // dualsense/switchpro only exist via hidmaestro, so static fallback keeps them offered.
    EXPECT(t.dualsenseMotionSupported);
    EXPECT_EQ(t.dualsenseMotionRequires, std::string("hidmaestro>=1.7"));
    EXPECT(t.dualsenseTouchpadSupported);
    EXPECT(t.dualsenseLightbarSupported);
    EXPECT(t.switchProMotionSupported);
    EXPECT_EQ(t.switchProMotionRequires, std::string("hidmaestro>=1.7"));
    EXPECT(t.mouseControlSupported);
    EXPECT(!t.mouseControlRequiresBus);
    EXPECT(t.rumbleSupported);
    EXPECT(!t.keyboardControlSupported);
}

static void test_deriveCatalogTraits_vigem_never_shadows_hidmaestro() {
    TEST("deriveCatalogTraits â€” unavailable vigem never shadows available hidmaestro");
    CatalogBackendTraits hmOnlyLive = deriveCatalogTraits({
        {BACKEND_ID_VIGEM, false, "DRIVER_MISSING"},
        {BACKEND_ID_HIDMAESTRO, true, ""},
    });
    EXPECT(hmOnlyLive.offersDS4);
    EXPECT(hmOnlyLive.ds4MicSupported);
    EXPECT(hmOnlyLive.ds4SpeakerSupported);
    EXPECT_EQ(hmOnlyLive.ds4MotionRequires, std::string("hidmaestro>=1.7"));

    TEST("deriveCatalogTraits â€” vigem listed first never shadows available hidmaestro DS4");
    CatalogBackendTraits bothLive = deriveCatalogTraits({
        {BACKEND_ID_VIGEM, true, ""},
        {BACKEND_ID_HIDMAESTRO, true, ""},
    });
    EXPECT(bothLive.offersDS4);
    EXPECT(bothLive.ds4MicSupported);
    EXPECT(bothLive.ds4SpeakerSupported);
    EXPECT_EQ(bothLive.ds4MotionRequires, std::string("hidmaestro>=1.7"));

    CatalogBackendTraits hmFirst = deriveCatalogTraits({
        {BACKEND_ID_HIDMAESTRO, true, ""},
        {BACKEND_ID_VIGEM, true, ""},
    });
    EXPECT(hmFirst.ds4MicSupported);
    EXPECT(hmFirst.ds4SpeakerSupported);
    EXPECT_EQ(hmFirst.ds4MotionRequires, std::string("hidmaestro>=1.7"));
}

static void test_uinput_advertises_no_lightbar_it_cannot_deliver() {
    TEST("uinput advertises no lightbar (evdev carries no RGB output channel)");
    const BackendDescriptor* uinput = backendDescriptorById(BACKEND_ID_UINPUT);
    EXPECT(uinput != nullptr);
    for (size_t i = 0; i < uinput->supportCount; ++i) { EXPECT(!uinput->support[i].lightbar); }

    CatalogBackendTraits t = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT(!t.ds4LightbarSupported);
    EXPECT(!t.dualsenseLightbarSupported);
    EXPECT(t.ds4TouchpadSupported);
    EXPECT(t.ds4MotionSupported);
    EXPECT(t.rumbleSupported);

    EXPECT(
        !contains(buildBackendsJson({{BACKEND_ID_UINPUT, true, ""}}, true), "\"lightbar\":true"));

    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_HIDMAESTRO, BACKEND_ID_MAC_HID}) {
        EXPECT(contains(buildBackendsJson({{id, true, ""}}, true), "\"lightbar\":true"));
    }
}

static void test_rawOutput_surfaces_hidmaestro_only() {
    TEST("triggerEffects/playerLeds ride only HIDMaestro's raw-output types");
    // HIDMaestro hands back the game's raw DS5/Switch output reports, so it is
    // the only backend that can source trigger effects and player LEDs.
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(hm != nullptr);
    for (size_t i = 0; i < hm->supportCount; ++i) {
        const BackendControllerSupport& cs = hm->support[i];
        const bool dualsenseFamily = cs.controllerType == CONTROLLER_TYPE_DUALSENSE ||
                                     cs.controllerType == CONTROLLER_TYPE_DUALSENSE_EDGE;
        if (dualsenseFamily) {
            EXPECT(cs.triggerEffects);
            EXPECT(cs.playerLeds);
        } else if (cs.controllerType == CONTROLLER_TYPE_SWITCHPRO) {
            EXPECT(!cs.triggerEffects);
            EXPECT(cs.playerLeds);
        } else {
            EXPECT(!cs.triggerEffects);
            EXPECT(!cs.playerLeds);
        }
    }
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_UINPUT, BACKEND_ID_MAC_HID}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr);
        for (size_t i = 0; i < d->supportCount; ++i) {
            EXPECT(!d->support[i].triggerEffects);
            EXPECT(!d->support[i].playerLeds);
        }
        EXPECT(!contains(buildBackendsJson({{id, true, ""}}, true), "\"triggerEffects\":true"));
        EXPECT(!contains(buildBackendsJson({{id, true, ""}}, true), "\"playerLeds\":true"));
    }
    const std::string json = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true);
    EXPECT(contains(json, "\"triggerEffects\":true"));
    EXPECT(contains(json, "\"playerLeds\":true"));

    // Traits aggregation carries them through for the catalog.
    CatalogBackendTraits t = deriveCatalogTraits({{BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT(t.dualsenseTriggerEffectsSupported);
    EXPECT(t.dualsensePlayerLedsSupported);
    EXPECT(t.switchProPlayerLedsSupported);
    // ViGEm first: DS4 stays the preferred vigem shape, but the hidmaestro-only
    // types still contribute their raw-output surfaces.
    CatalogBackendTraits u =
        deriveCatalogTraits({{BACKEND_ID_VIGEM, true, ""}, {BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT(u.dualsenseTriggerEffectsSupported);
    EXPECT(u.dualsensePlayerLedsSupported);
    EXPECT(u.switchProPlayerLedsSupported);
    CatalogBackendTraits v = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT(!v.dualsenseTriggerEffectsSupported);
    EXPECT(!v.dualsensePlayerLedsSupported);
    EXPECT(!v.switchProPlayerLedsSupported);
}

static void test_controllerAudio_surfaces_hidmaestroSonyOnly() {
    TEST("mic/speaker ride only HIDMaestro's two Sony types");
    // Controller audio needs a composite (USB-audio) persona, which only
    // HIDMaestro can materialize, and only the DualShock 4 v2 and DualSense
    // have audio endpoints worth emulating in the first place.
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(hm != nullptr);
    for (size_t i = 0; i < hm->supportCount; ++i) {
        const BackendControllerSupport& cs = hm->support[i];
        const bool sony = cs.controllerType == CONTROLLER_TYPE_PLAYSTATION ||
                          cs.controllerType == CONTROLLER_TYPE_DUALSENSE ||
                          cs.controllerType == CONTROLLER_TYPE_DUALSENSE_EDGE;
        EXPECT_EQ(cs.mic, sony);
        EXPECT_EQ(cs.speaker, sony);
        // Both directions ship together: a pad's audio function carries the
        // headset jack and the microphone as one interface.
        EXPECT_EQ(cs.mic, cs.speaker);
        // The haptics lanes ride the DualSense endpoint, the Edge's included:
        // the DualShock 4 v2 function is headset-only.
        EXPECT_EQ(cs.hapticAudio, cs.controllerType == CONTROLLER_TYPE_DUALSENSE ||
                                      cs.controllerType == CONTROLLER_TYPE_DUALSENSE_EDGE);
    }
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_UINPUT, BACKEND_ID_MAC_HID}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr);
        for (size_t i = 0; i < d->supportCount; ++i) {
            EXPECT(!d->support[i].mic);
            EXPECT(!d->support[i].speaker);
            EXPECT(!d->support[i].hapticAudio);
        }
        EXPECT(!contains(buildBackendsJson({{id, true, ""}}, true), "\"mic\":true"));
        EXPECT(!contains(buildBackendsJson({{id, true, ""}}, true), "\"speaker\":true"));
        EXPECT(!contains(buildBackendsJson({{id, true, ""}}, true), "\"hapticAudio\":true"));
    }
    const std::string json = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true);
    EXPECT(contains(json, "\"mic\":true"));
    EXPECT(contains(json, "\"speaker\":true"));
    EXPECT(contains(json, "\"hapticAudio\":true"));

    // Traits aggregation carries them to the catalog for both Sony types.
    CatalogBackendTraits t = deriveCatalogTraits({{BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT(t.ds4MicSupported);
    EXPECT(t.ds4SpeakerSupported);
    EXPECT(t.dualsenseMicSupported);
    EXPECT(t.dualsenseSpeakerSupported);
    EXPECT(t.dualsenseHapticAudioSupported);

    // When both ViGEm and HIDMaestro are available, HIDMaestro's richer DS4
    // audio capabilities merge in rather than being shadowed by ViGEm's order.
    CatalogBackendTraits u =
        deriveCatalogTraits({{BACKEND_ID_VIGEM, true, ""}, {BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT(u.ds4MicSupported);
    EXPECT(u.ds4SpeakerSupported);
    EXPECT_EQ(u.ds4MotionRequires, std::string("hidmaestro>=1.7"));
    EXPECT(u.dualsenseMicSupported);
    EXPECT(u.dualsenseSpeakerSupported);
    EXPECT(u.dualsenseHapticAudioSupported);

    // When only ViGEm is available, DS4 accurately reports no audio.
    CatalogBackendTraits vigemOnly = deriveCatalogTraits(
        {{BACKEND_ID_VIGEM, true, ""}, {BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"}});
    EXPECT(!vigemOnly.ds4MicSupported);
    EXPECT(!vigemOnly.ds4SpeakerSupported);

    CatalogBackendTraits v = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT(!v.ds4MicSupported);
    EXPECT(!v.ds4SpeakerSupported);
    EXPECT(!v.dualsenseMicSupported);
    EXPECT(!v.dualsenseSpeakerSupported);
    EXPECT(!v.dualsenseHapticAudioSupported);
}

static uint32_t extButtonsOf(const BackendDescriptor* d, uint8_t type) {
    for (size_t i = 0; i < d->supportCount; ++i) {
        if (d->support[i].controllerType == type) return d->support[i].extButtons;
    }
    return 0;
}

static void test_extendedButtons_surface_where_a_persona_has_room() {
    TEST("extendedButtons: the Switch Pro has room for misc1 (Capture) on HIDMaestro and uinput");
    for (const char* id : {BACKEND_ID_HIDMAESTRO, BACKEND_ID_UINPUT}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr);
        EXPECT_EQ(extButtonsOf(d, CONTROLLER_TYPE_SWITCHPRO), EXT_BUTTON_MISC1);
        EXPECT_EQ(extButtonsOf(d, CONTROLLER_TYPE_XBOX), 0u);
        EXPECT_EQ(extButtonsOf(d, CONTROLLER_TYPE_PLAYSTATION), 0u);
        EXPECT_EQ(extButtonsOf(d, CONTROLLER_TYPE_DUALSENSE), 0u);
    }

    TEST("extendedButtons: ViGEm and macOS have room for none");
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_MAC_HID}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr);
        for (size_t i = 0; i < d->supportCount; ++i) EXPECT_EQ(d->support[i].extButtons, 0u);
    }

    TEST("extendedButtons: capabilities lists each type's slugs, and an empty list for none");
    Json parsed;
    EXPECT(jsonParse(buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true), parsed));
    const Json& controllers = parsed[0]["controllers"];
    EXPECT_EQ(controllers.size(), static_cast<size_t>(5));
    for (const Json& c : controllers) {
        const int type = c["type"].get<int>();
        const Json paddles =
            Json::array({"rightPaddle1", "leftPaddle1", "rightPaddle2", "leftPaddle2"});
        const Json none = Json::array();
        const Json expected = type == CONTROLLER_TYPE_SWITCHPRO        ? Json::array({"misc1"})
                              : type == CONTROLLER_TYPE_DUALSENSE_EDGE ? paddles
                                                                       : none;
        EXPECT(c.contains("extendedButtons") && c["extendedButtons"] == expected);
    }

    TEST("extendedButtons: the catalog traits take the preferred materializer's");
    const CatalogBackendTraits hmTraits = deriveCatalogTraits({{BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT_EQ(hmTraits.switchProExtButtons, EXT_BUTTON_MISC1);
    EXPECT_EQ(hmTraits.xboxExtButtons | hmTraits.ds4ExtButtons | hmTraits.dualsenseExtButtons, 0u);
    const CatalogBackendTraits uinputTraits = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT_EQ(uinputTraits.switchProExtButtons, EXT_BUTTON_MISC1);
    const CatalogBackendTraits macTraits = deriveCatalogTraits({{BACKEND_ID_MAC_HID, true, ""}});
    EXPECT_EQ(macTraits.ds4ExtButtons, 0u);
}

static const BackendControllerSupport* rowOf(const BackendDescriptor* d, uint8_t type) {
    for (size_t i = 0; i < d->supportCount; ++i) {
        if (d->support[i].controllerType == type) return &d->support[i];
    }
    return nullptr;
}

static void test_dualSenseEdge_is_the_dualsense_plus_its_back_buttons() {
    TEST("DualSense Edge: on HIDMaestro and uinput, the DualSense's row plus the four paddles");
    for (const char* id : {BACKEND_ID_HIDMAESTRO, BACKEND_ID_UINPUT}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr);
        const BackendControllerSupport* edge = rowOf(d, CONTROLLER_TYPE_DUALSENSE_EDGE);
        const BackendControllerSupport* ds5 = rowOf(d, CONTROLLER_TYPE_DUALSENSE);
        EXPECT(edge != nullptr && ds5 != nullptr);
        if (edge == nullptr || ds5 == nullptr) continue;
        EXPECT_EQ(edge->motion, ds5->motion);
        EXPECT_EQ(edge->touchpad, ds5->touchpad);
        EXPECT_EQ(edge->lightbar, ds5->lightbar);
        EXPECT_EQ(std::string(edge->motionRequires), std::string(ds5->motionRequires));
        EXPECT_EQ(edge->triggerEffects, ds5->triggerEffects);
        EXPECT_EQ(edge->playerLeds, ds5->playerLeds);
        EXPECT_EQ(edge->mic, ds5->mic);
        EXPECT_EQ(edge->speaker, ds5->speaker);
        EXPECT_EQ(edge->hapticAudio, ds5->hapticAudio);
        EXPECT_EQ(edge->facts.threadWakeups, ds5->facts.threadWakeups);
        EXPECT_EQ(edge->extButtons, EDGE_PADDLES);
    }

    TEST("DualSense Edge: ViGEm and macOS cannot build one, so they do not offer it");
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_MAC_HID, BACKEND_ID_NONE}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr && rowOf(d, CONTROLLER_TYPE_DUALSENSE_EDGE) == nullptr);
        EXPECT(!deriveCatalogTraits({{id, true, ""}}).offersDualSenseEdge);
    }

    TEST("DualSense Edge: the catalog traits take its preferred materializer's surface");
    const CatalogBackendTraits t =
        deriveCatalogTraits({{BACKEND_ID_VIGEM, true, ""}, {BACKEND_ID_HIDMAESTRO, true, ""}});
    EXPECT(t.offersDualSenseEdge);
    EXPECT(t.dualsenseEdgeMotionSupported);
    EXPECT_EQ(t.dualsenseEdgeMotionRequires, std::string("hidmaestro>=1.7"));
    EXPECT(t.dualsenseEdgeTouchpadSupported);
    EXPECT(t.dualsenseEdgeLightbarSupported);
    EXPECT(t.dualsenseEdgeTriggerEffectsSupported);
    EXPECT(t.dualsenseEdgePlayerLedsSupported);
    EXPECT(t.dualsenseEdgeMicSupported);
    EXPECT(t.dualsenseEdgeSpeakerSupported);
    EXPECT(t.dualsenseEdgeHapticAudioSupported);
    EXPECT_EQ(t.dualsenseEdgeExtButtons, EDGE_PADDLES);
    const CatalogBackendTraits linuxHost = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT(linuxHost.offersDualSenseEdge);
    EXPECT(!linuxHost.dualsenseEdgeLightbarSupported);
    EXPECT_EQ(linuxHost.dualsenseEdgeExtButtons, EDGE_PADDLES);

    TEST("DualSense Edge: no backend offers it without the DualSense, so it is never alone");
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_HIDMAESTRO, BACKEND_ID_UINPUT,
                           BACKEND_ID_MAC_HID, BACKEND_ID_NONE}) {
        const CatalogBackendTraits one = deriveCatalogTraits({{id, true, ""}});
        EXPECT(!one.offersDualSenseEdge || one.offersDualSense);
    }
}

static void test_deriveCatalogTraits_uinput_matches_legacy() {
    TEST("deriveCatalogTraits â€” uinput reproduces the historical Linux traits");
    CatalogBackendTraits t = deriveCatalogTraits({{BACKEND_ID_UINPUT, true, ""}});
    EXPECT(t.offersXbox);
    EXPECT(t.offersDS4);
    EXPECT(t.offersDualSense);
    EXPECT(t.offersSwitchPro);
    EXPECT(t.ds4MotionSupported);
    EXPECT_EQ(t.ds4MotionRequires, std::string(""));
    EXPECT(t.dualsenseMotionSupported);
    EXPECT_EQ(t.dualsenseMotionRequires, std::string(""));
    EXPECT(t.switchProMotionSupported);
    EXPECT(t.mouseControlSupported);
    EXPECT(t.mouseControlRequiresBus);
    EXPECT(t.rumbleSupported);
}

static void test_deriveCatalogTraits_machid_matches_legacy() {
    TEST("deriveCatalogTraits â€” machid/none reproduce the historical macOS traits");
    for (const char* id : {BACKEND_ID_MAC_HID, BACKEND_ID_NONE}) {
        CatalogBackendTraits t = deriveCatalogTraits({{id, false, ""}});
        EXPECT(!t.offersXbox);
        EXPECT(t.offersDS4);
        EXPECT(!t.offersDualSense);
        EXPECT(!t.offersSwitchPro);
        EXPECT(t.ds4MotionSupported);
        EXPECT_EQ(t.ds4MotionRequires, std::string(""));
        EXPECT(t.ds4TouchpadSupported);
        EXPECT(t.ds4LightbarSupported);
        EXPECT(!t.mouseControlSupported);
        EXPECT(t.rumbleSupported);
    }
}

static void test_deriveCatalogTraits_both_down_preserves_static_union() {
    TEST("deriveCatalogTraits â€” all down keeps full static catalog union");
    std::vector<BackendRuntimeStatus> up = {{BACKEND_ID_VIGEM, true, ""},
                                            {BACKEND_ID_HIDMAESTRO, true, ""}};
    std::vector<BackendRuntimeStatus> down = {{BACKEND_ID_VIGEM, false, "DRIVER_MISSING"},
                                              {BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"}};
    CatalogBackendTraits a = deriveCatalogTraits(up);
    CatalogBackendTraits b = deriveCatalogTraits(down);
    EXPECT_EQ(a.offersDualSense, b.offersDualSense);
    EXPECT_EQ(a.ds4MicSupported, b.ds4MicSupported);
    EXPECT_EQ(a.ds4SpeakerSupported, b.ds4SpeakerSupported);
    EXPECT_EQ(a.ds4MotionRequires, b.ds4MotionRequires);
    EXPECT_EQ(a.mouseControlSupported, b.mouseControlSupported);
}

static void test_deriveCatalogTraits_empty_and_unknown() {
    TEST("deriveCatalogTraits â€” empty list and unknown ids fold to nothing");
    CatalogBackendTraits t = deriveCatalogTraits({{"phantom-backend", true, ""}});
    EXPECT(!t.offersXbox);
    EXPECT(!t.offersDS4);
    EXPECT(!t.offersDualSense);
    EXPECT(!t.offersSwitchPro);
    EXPECT(!t.mouseControlSupported);
    EXPECT(!t.rumbleSupported);
    CatalogBackendTraits e = deriveCatalogTraits({});
    EXPECT(!e.offersDS4);
}

static void test_estimateCost_matches_the_documented_table() {
    TEST("estimateCost â€” documented rows, evaluated at compile time");
    constexpr SubmitPathFacts kernelDirect{1, 0, 0, false, 0};
    constexpr SubmitPathFacts hmSony{2, 1, 0, false, 0};
    constexpr SubmitPathFacts hmXbox{3, 2, 0, false, 0};

    static_assert(estimateCost(kernelDirect).nominalUs == 2, "kernel-direct nominal");
    static_assert(estimateCost(kernelDirect).tailUs == 5, "kernel-direct tail");
    static_assert(estimateCost(kernelDirect).score == 2, "kernel-direct score");
    static_assert(tierForScore(estimateCost(kernelDirect).score) == LatencyTier::Lowest, "");

    static_assert(estimateCost(hmSony).nominalUs == 19, "one wakeup nominal");
    static_assert(estimateCost(hmSony).tailUs == 260, "one wakeup tail");
    static_assert(estimateCost(hmSony).score == 45, "one wakeup score");
    static_assert(tierForScore(estimateCost(hmSony).score) == LatencyTier::Low, "");

    static_assert(estimateCost(hmXbox).nominalUs == 36, "two wakeups nominal");
    static_assert(estimateCost(hmXbox).tailUs == 515, "two wakeups tail");
    static_assert(estimateCost(hmXbox).score == 87, "two wakeups score");
    static_assert(tierForScore(estimateCost(hmXbox).score) == LatencyTier::Medium, "");

    constexpr SubmitPathFacts polled{1, 0, 0, false, 1000};
    static_assert(estimateCost(polled).nominalUs == 502, "poll nominal is T/2");
    static_assert(estimateCost(polled).tailUs == 1005, "poll tail is T");
    constexpr SubmitPathFacts managed{1, 1, 0, true, 0};
    static_assert(estimateCost(managed).tailUs == 2255, "managed runtime dominates the tail");

    EXPECT_EQ(std::string(submitPathName(kernelDirect)), std::string("kernel-direct"));
    EXPECT_EQ(std::string(submitPathName(hmXbox)), std::string("usermode-shm"));
    constexpr SubmitPathFacts brokered{2, 2, 1, false, 0};
    EXPECT_EQ(std::string(submitPathName(brokered)), std::string("usermode-broker"));
}

static void test_derived_tier_separates_rows_within_one_backend() {
    TEST("hidmaestro xbox ranks worse than hidmaestro ds4, with no special case");
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(hm != nullptr);
    EXPECT(tierFor(hm, CONTROLLER_TYPE_XBOX) == LatencyTier::Medium);
    EXPECT(tierFor(hm, CONTROLLER_TYPE_PLAYSTATION) == LatencyTier::Low);
    EXPECT(tierFor(hm, CONTROLLER_TYPE_DUALSENSE) == LatencyTier::Low);
    EXPECT(tierFor(hm, CONTROLLER_TYPE_SWITCHPRO) == LatencyTier::Low);
    EXPECT(latencyTierRank(tierFor(hm, CONTROLLER_TYPE_PLAYSTATION)) <
           latencyTierRank(tierFor(hm, CONTROLLER_TYPE_XBOX)));

    const BackendDescriptor* uinput = backendDescriptorById(BACKEND_ID_UINPUT);
    EXPECT(uinput != nullptr);
    EXPECT(tierFor(uinput, CONTROLLER_TYPE_XBOX) == LatencyTier::Lowest);
    EXPECT(tierFor(uinput, CONTROLLER_TYPE_SWITCHPRO) == LatencyTier::Lowest);
}

// `audio` is the one runtime-switched field on a backend element: the
// per-controller mic/speaker columns say what the backend COULD materialize,
// and this says whether this host will ask it to. A client reading only the
// columns would offer a microphone a host has switched off, so both must be
// present and both must be right.
static void test_buildBackendsJson_audio_reflects_the_setting() {
    TEST("buildBackendsJson — audio true only when the setting is on AND the backend can");
    const std::string on = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true);
    EXPECT(contains(on, "\"audio\":true"));

    const std::string off = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, false);
    EXPECT(contains(off, "\"audio\":false"));
    EXPECT(!contains(off, "\"audio\":true"));

    TEST("a backend with no audio-capable type reports false whatever the setting");
    for (const char* id : {BACKEND_ID_VIGEM, BACKEND_ID_UINPUT, BACKEND_ID_MAC_HID}) {
        EXPECT(contains(buildBackendsJson({{id, true, ""}}, true), "\"audio\":false"));
        EXPECT(contains(buildBackendsJson({{id, true, ""}}, false), "\"audio\":false"));
    }

    TEST("backendCanCarryAudio is the static half of that decision");
    const BackendDescriptor* hm = backendDescriptorById(BACKEND_ID_HIDMAESTRO);
    EXPECT(hm != nullptr && backendCanCarryAudio(*hm));
    for (const char* id :
         {BACKEND_ID_VIGEM, BACKEND_ID_UINPUT, BACKEND_ID_MAC_HID, BACKEND_ID_NONE}) {
        const BackendDescriptor* d = backendDescriptorById(id);
        EXPECT(d != nullptr && !backendCanCarryAudio(*d));
    }

    TEST("turning the setting off leaves the static capability columns alone");
    // The catalog is keyed on server version + locale, so it must not move
    // with an install-time switch; only `audio` may.
    EXPECT(contains(off, "\"mic\":true"));
    EXPECT(contains(off, "\"speaker\":true"));
    EXPECT(contains(off, "\"kernelMode\":false")); // audio does not rewrite the input path

    TEST("the field parses as a real boolean, not as text");
    Json parsed;
    EXPECT(jsonParse(on, parsed));
    EXPECT(parsed.is_array() && parsed.size() == 1);
    if (parsed.is_array() && parsed.size() == 1) {
        EXPECT(parsed[0].contains("audio"));
        EXPECT(parsed[0]["audio"].is_boolean());
        EXPECT_EQ(parsed[0]["audio"].get<bool>(), true);
    }
}

static void test_buildBackendsJson_lifecycle_and_submit_latency() {
    TEST("buildBackendsJson â€” lifecycle, driverVersion, derived detail block");
    std::vector<BackendRuntimeStatus> statuses = {{BACKEND_ID_VIGEM, true, ""}};
    std::string json = buildBackendsJson(statuses, true);
    EXPECT(contains(json, "\"lifecycle\":\"eol\""));
    EXPECT(contains(json, "\"eolDate\":\"2023-11-02\""));
    EXPECT(contains(json, "\"driverVersion\":null"));
    EXPECT(contains(json, "\"submitPath\":\"kernel-direct\""));
    EXPECT(contains(json, "\"nominalUs\":2"));
    EXPECT(contains(json, "\"tailUs\":5"));
    EXPECT(contains(json, "\"score\":2"));
    EXPECT(contains(json, "\"kernelCrossings\":1"));
    EXPECT(contains(json, "\"threadWakeups\":0"));
    EXPECT(contains(json, "\"managedRuntime\":false"));
    EXPECT(contains(json, "\"pollIntervalUs\":0"));
    EXPECT(contains(json, "\"motionRequires\":\"vigembus>=1.17\""));
    EXPECT(contains(json, "\"motionRequires\":null"));

    std::vector<BackendRuntimeStatus> withVersion = {
        {BACKEND_ID_VIGEM, true, std::string(), "1.22.0"}};
    EXPECT(contains(buildBackendsJson(withVersion, true), "\"driverVersion\":\"1.22.0\""));

    std::string hmJson = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true);
    EXPECT(contains(hmJson, "\"lifecycle\":\"supported\""));
    EXPECT(contains(hmJson, "\"eolDate\":null"));
    EXPECT(contains(hmJson, "\"submitPath\":\"usermode-shm\""));
    EXPECT(contains(hmJson, "\"threadWakeups\":2"));
    EXPECT(contains(hmJson, "\"threadWakeups\":1"));
}

static void test_buildBackendsJson_stays_backwards_compatible() {
    TEST("buildBackendsJson â€” flat latency/latencyRank still emitted");
    std::string json = buildBackendsJson({{BACKEND_ID_HIDMAESTRO, true, ""}}, true);
    EXPECT(contains(json, "\"latency\":\"medium\""));
    EXPECT(contains(json, "\"latencyRank\":2"));
    EXPECT(contains(json, "\"latency\":\"low\""));
    EXPECT(contains(json, "\"latencyRank\":1"));
    EXPECT(contains(json, "\"type\":0"));
    EXPECT(contains(json, "\"name\":\"xbox\""));
    EXPECT(contains(json, "\"motion\":true"));
    EXPECT(contains(json, "\"touchpad\":true"));
    EXPECT(contains(json, "\"lightbar\":true"));
}

static void test_buildBackendsJson_parses_and_agrees_with_itself() {
    TEST("buildBackendsJson â€” valid JSON, flat fields agree with the detail block");
    std::vector<BackendRuntimeStatus> statuses = {
        {BACKEND_ID_VIGEM, true, ""},
        {BACKEND_ID_HIDMAESTRO, false, "DRIVER_MISSING"},
    };
    Json parsed;
    EXPECT(jsonParse(buildBackendsJson(statuses, true), parsed));
    EXPECT(parsed.is_array());
    EXPECT_EQ(parsed.size(), static_cast<size_t>(2));

    const Json& vigem = parsed[0];
    EXPECT_EQ(vigem["id"].get<std::string>(), std::string("vigem"));
    EXPECT(vigem["errorCode"].is_null());
    EXPECT(vigem["driverVersion"].is_null());
    EXPECT_EQ(vigem["lifecycle"].get<std::string>(), std::string("eol"));
    EXPECT_EQ(vigem["eolDate"].get<std::string>(), std::string("2023-11-02"));
    EXPECT(vigem["controllers"].is_array());

    const Json& xbox = vigem["controllers"][0];
    EXPECT(xbox["motionRequires"].is_null());
    EXPECT_EQ(xbox["latency"].get<std::string>(), std::string("lowest"));
    const Json& sl = xbox["submitLatency"];
    EXPECT_EQ(sl["submitPath"].get<std::string>(), std::string("kernel-direct"));
    EXPECT_EQ(sl["score"].get<int>(), 2);
    EXPECT_EQ(sl["nominalUs"].get<int>(), 2);
    EXPECT_EQ(sl["tailUs"].get<int>(), 5);
    EXPECT_EQ(sl["facts"]["kernelCrossings"].get<int>(), 1);
    EXPECT_EQ(sl["facts"]["threadWakeups"].get<int>(), 0);
    EXPECT_EQ(xbox["latencyRank"].get<int>(), sl["rank"].get<int>());
    EXPECT_EQ(xbox["latency"].get<std::string>(), sl["tier"].get<std::string>());

    const Json& hm = parsed[1];
    EXPECT_EQ(hm["errorCode"].get<std::string>(), std::string("DRIVER_MISSING"));
    EXPECT_EQ(hm["lifecycle"].get<std::string>(), std::string("supported"));
    EXPECT(hm["eolDate"].is_null());
    const Json& hmXbox = hm["controllers"][0];
    EXPECT_EQ(hmXbox["submitLatency"]["facts"]["threadWakeups"].get<int>(), 2);
    EXPECT_EQ(hmXbox["latencyRank"].get<int>(), 2);
    const Json& hmDs4 = hm["controllers"][1];
    EXPECT_EQ(hmDs4["submitLatency"]["facts"]["threadWakeups"].get<int>(), 1);
    EXPECT_EQ(hmDs4["latencyRank"].get<int>(), 1);
    EXPECT_EQ(hmDs4["motionRequires"].get<std::string>(), std::string("hidmaestro>=1.7"));
}

static void test_driverVersionState_derivation() {
    TEST("driverVersionState: both sides known compare numerically");
    EXPECT_EQ(std::string(driverVersionState("1.21.442.0", "1.21.442.0")),
              std::string(DRIVER_VERSION_STATE_CURRENT));
    EXPECT_EQ(std::string(driverVersionState("1.19.144.0", "1.21.442.0")),
              std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(std::string(driverVersionState("1.4.7.12", "1.4.7.12")),
              std::string(DRIVER_VERSION_STATE_CURRENT));
    EXPECT_EQ(std::string(driverVersionState("1.4.8.0", "1.4.7.12")),
              std::string(DRIVER_VERSION_STATE_NEWER));

    TEST("driverVersionState: an unread or unpinned side is unknown, never inferred");
    EXPECT_EQ(std::string(driverVersionState("", "1.21.442.0")),
              std::string(DRIVER_VERSION_STATE_UNKNOWN));
    EXPECT_EQ(std::string(driverVersionState("1.21.442.0", "")),
              std::string(DRIVER_VERSION_STATE_UNKNOWN));
    EXPECT_EQ(std::string(driverVersionState("", "")), std::string(DRIVER_VERSION_STATE_UNKNOWN));
}

static void test_bundled_pins_are_the_driver_binaries_not_the_installers() {
    TEST("driver_pins.h: the versions the banner compares are the driver binaries' own");
    EXPECT_EQ(std::string(SATELLITE_VIGEMBUS_BUNDLED_DRIVER_VERSION), std::string("1.21.442.0"));
    EXPECT_EQ(std::string(SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION), std::string("2.4.3.2031"));

    TEST("driver_pins.h: the release versions are separate and are not compared");
    EXPECT_EQ(std::string(SATELLITE_VIGEMBUS_BUNDLED_VERSION), std::string("1.22.0"));
    EXPECT_EQ(std::string(SATELLITE_HIDMAESTRO_SDK_VERSION), std::string("2.4.3"));
    EXPECT_EQ(
        std::string(driverVersionState("1.21.442.0", SATELLITE_VIGEMBUS_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_CURRENT));
    EXPECT_EQ(
        std::string(driverVersionState("2.4.3.2031", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_CURRENT));
    // Older driver versions (1.x, 2.0.x, 2.1.0, 2.4.0..2.4.2) read as outdated
    // against the bundled 2.4.3.2031 INF version.
    EXPECT_EQ(
        std::string(driverVersionState("1.4.7.12", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("1.8.1.958", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("1.8.1.2248", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("2.0.0.2201", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("2.1.0.1716", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("2.4.0.100", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("2.4.2.100", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_OUTDATED));
    EXPECT_EQ(
        std::string(driverVersionState("2.5.0.1", SATELLITE_HIDMAESTRO_BUNDLED_DRIVER_VERSION)),
        std::string(DRIVER_VERSION_STATE_NEWER));
}

static void test_buildBackendsJson_driver_version_fields() {
    TEST("buildBackendsJson: driverVersion/bundledVersion/versionState/restartPending/"
         "runningDriverVersion/upgradeRequired ride each entry");
    std::vector<BackendRuntimeStatus> statuses = {
        {BACKEND_ID_VIGEM, true, "", "1.19.144.0", "1.21.442.0", true},
        {BACKEND_ID_HIDMAESTRO, true, "", "2.4.3.2031", "2.4.3.2031", false, "2.1.0", false},
    };
    Json j = Json::parse(buildBackendsJson(statuses, true));
    EXPECT(j.is_array() && j.size() == 2);
    const Json& v = j[0];
    EXPECT_EQ(v["driverVersion"].get<std::string>(), std::string("1.19.144.0"));
    EXPECT_EQ(v["bundledVersion"].get<std::string>(), std::string("1.21.442.0"));
    EXPECT_EQ(v["versionState"].get<std::string>(), std::string("outdated"));
    EXPECT_EQ(v["restartPending"].get<bool>(), true);
    EXPECT(v["runningDriverVersion"].is_null());
    EXPECT_EQ(v["upgradeRequired"].get<bool>(), false);
    const Json& hm = j[1];
    EXPECT_EQ(hm["driverVersion"].get<std::string>(), std::string("2.4.3.2031"));
    EXPECT_EQ(hm["versionState"].get<std::string>(), std::string("current"));
    EXPECT_EQ(hm["restartPending"].get<bool>(), false);
    EXPECT_EQ(hm["runningDriverVersion"].get<std::string>(), std::string("2.1.0"));
    EXPECT_EQ(hm["upgradeRequired"].get<bool>(), false);

    TEST("buildBackendsJson: protocol-incompatible 1.x HIDMaestro sets upgradeRequired");
    Json legacy = Json::parse(buildBackendsJson(
        {{BACKEND_ID_HIDMAESTRO, true, "", "1.8.1.2248", "2.4.3.2031", false, "", true}}, true));
    EXPECT_EQ(legacy[0]["versionState"].get<std::string>(), std::string("outdated"));
    EXPECT_EQ(legacy[0]["upgradeRequired"].get<bool>(), true);
    EXPECT(legacy[0]["runningDriverVersion"].is_null());

    TEST("buildBackendsJson: a host that read nothing reports nulls and unknown");
    Json u = Json::parse(buildBackendsJson({{BACKEND_ID_UINPUT, true, ""}}, true));
    EXPECT(u[0]["driverVersion"].is_null());
    EXPECT(u[0]["bundledVersion"].is_null());
    EXPECT_EQ(u[0]["versionState"].get<std::string>(), std::string("unknown"));
    EXPECT_EQ(u[0]["restartPending"].get<bool>(), false);
    EXPECT(u[0]["runningDriverVersion"].is_null());
    EXPECT_EQ(u[0]["upgradeRequired"].get<bool>(), false);

    TEST("buildBackendsJson: a missing driver still carries the bundled version it would get");
    Json m = Json::parse(buildBackendsJson(
        {{BACKEND_ID_VIGEM, false, "DRIVER_MISSING", "", "1.21.442.0", false}}, true));
    EXPECT(m[0]["driverVersion"].is_null());
    EXPECT_EQ(m[0]["bundledVersion"].get<std::string>(), std::string("1.21.442.0"));
    EXPECT_EQ(m[0]["versionState"].get<std::string>(), std::string("unknown"));
    EXPECT_EQ(m[0]["errorCode"].get<std::string>(), std::string("DRIVER_MISSING"));
    EXPECT(m[0]["runningDriverVersion"].is_null());
    EXPECT_EQ(m[0]["upgradeRequired"].get<bool>(), false);
    TEST("buildBackendsJson: escapes quotes, backslashes, and control chars in runtime fields");
    const std::string unsafeJson =
        buildBackendsJson({{BACKEND_ID_HIDMAESTRO, false, "ERR\"\\\n\x01", "1.0\"beta"}}, true);
    Json unsafeParsed;
    EXPECT(jsonParse(unsafeJson, unsafeParsed));
    EXPECT_EQ(unsafeParsed[0]["errorCode"].get<std::string>(), std::string("ERR\"\\\n\x01"));
    EXPECT_EQ(unsafeParsed[0]["driverVersion"].get<std::string>(), std::string("1.0\"beta"));
}

int main() {
    return satellite::test::runMain("backend_registry", [] {
        test_latencyTier_names_and_ranks();
        test_driverVersionState_derivation();
        test_bundled_pins_are_the_driver_binaries_not_the_installers();
        test_buildBackendsJson_driver_version_fields();
        test_buildBackendsJson_parses_and_agrees_with_itself();
        test_estimateCost_matches_the_documented_table();
        test_derived_tier_separates_rows_within_one_backend();
        test_buildBackendsJson_audio_reflects_the_setting();
        test_buildBackendsJson_lifecycle_and_submit_latency();
        test_buildBackendsJson_stays_backwards_compatible();
        test_descriptorById_known_and_unknown();
        test_cross_backend_latency_is_comparable();
        test_hidmaestro_widens_the_windows_type_set();
        test_buildBackendsJson_available_backend();
        test_buildBackendsJson_unavailable_backend();
        test_buildBackendsJson_skips_unknown_ids();
        test_buildBackendsJson_empty_and_multi();
        test_deriveCatalogTraits_windows_union();
        test_deriveCatalogTraits_vigem_never_shadows_hidmaestro();
        test_uinput_advertises_no_lightbar_it_cannot_deliver();
        test_rawOutput_surfaces_hidmaestro_only();
        test_controllerAudio_surfaces_hidmaestroSonyOnly();
        test_extendedButtons_surface_where_a_persona_has_room();
        test_dualSenseEdge_is_the_dualsense_plus_its_back_buttons();
        test_deriveCatalogTraits_uinput_matches_legacy();
        test_deriveCatalogTraits_machid_matches_legacy();
        test_deriveCatalogTraits_both_down_preserves_static_union();
        test_deriveCatalogTraits_empty_and_unknown();
    });
}
