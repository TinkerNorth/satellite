// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/backend_registry.h"

#include "core/gamepad_backend.h" // BACKEND_ID_*
#include "core/semver.h"
#include "core/types.h" // CONTROLLER_TYPE_*, controllerTypeName

#include <cstring>
#include <iterator>

namespace satellite {

const char* latencyTierName(LatencyTier tier) {
    switch (tier) {
    case LatencyTier::Lowest:
        return "lowest";
    case LatencyTier::Low:
        return "low";
    case LatencyTier::Medium:
        return "medium";
    case LatencyTier::High:
        return "high";
    }
    return "low";
}

uint8_t latencyTierRank(LatencyTier tier) { return static_cast<uint8_t>(tier); }

namespace {

constexpr SubmitPathFacts kFactsKernelDirect{1, 0, 0, false, 0};
constexpr SubmitPathFacts kFactsHidMaestroSony{2, 1, 0, false, 0};
constexpr SubmitPathFacts kFactsHidMaestroXbox{3, 2, 0, false, 0};

constexpr BackendControllerSupport kVigemSupport[] = {
    {CONTROLLER_TYPE_XBOX, kFactsKernelDirect, false, false, false, ""},
    {CONTROLLER_TYPE_PLAYSTATION, kFactsKernelDirect, true, true, true, "vigembus>=1.17"},
};
// Trailing columns are triggerEffects, playerLeds, mic, speaker, hapticAudio,
// extButtons.
// Only the Sony pads have real audio endpoints to emulate (the DualShock 4 v2,
// DualSense and DualSense Edge composite personas); an Xbox pad and a Switch
// Pro have none, so they advertise none. Haptic lanes exist on the DualSense
// endpoint, which the Edge's copies.
constexpr BackendControllerSupport kHidMaestroSupport[] = {
    {CONTROLLER_TYPE_XBOX, kFactsHidMaestroXbox, false, false, false, ""},
    {CONTROLLER_TYPE_PLAYSTATION, kFactsHidMaestroSony, true, true, true, "hidmaestro>=1.7", false,
     false, true, true},
    {CONTROLLER_TYPE_DUALSENSE, kFactsHidMaestroSony, true, true, true, "hidmaestro>=1.7", true,
     true, true, true, true},
    {CONTROLLER_TYPE_SWITCHPRO, kFactsHidMaestroSony, true, false, false, "hidmaestro>=1.7", false,
     true, false, false, false, EXT_BUTTON_MISC1},
    {CONTROLLER_TYPE_DUALSENSE_EDGE, kFactsHidMaestroSony, true, true, true, "hidmaestro>=1.7",
     true, true, true, true, true, EXT_BUTTON_PADDLES},
};
constexpr BackendControllerSupport kUinputSupport[] = {
    {CONTROLLER_TYPE_XBOX, kFactsKernelDirect, false, false, false, ""},
    {CONTROLLER_TYPE_PLAYSTATION, kFactsKernelDirect, true, true, false, ""},
    {CONTROLLER_TYPE_DUALSENSE, kFactsKernelDirect, true, true, false, ""},
    {CONTROLLER_TYPE_SWITCHPRO, kFactsKernelDirect, true, false, false, "", false, false, false,
     false, false, EXT_BUTTON_MISC1},
    {CONTROLLER_TYPE_DUALSENSE_EDGE, kFactsKernelDirect, true, true, false, "", false, false, false,
     false, false, EXT_BUTTON_PADDLES},
};
constexpr BackendControllerSupport kMacHidSupport[] = {
    {CONTROLLER_TYPE_PLAYSTATION, kFactsKernelDirect, true, true, true, ""},
};

const BackendDescriptor kBackends[] = {
    {BACKEND_ID_VIGEM, "Nefarius Software Solutions", "ViGEmBus", true, true, true,
     BACKEND_LIFECYCLE_EOL, "2023-11-02", kVigemSupport, std::size(kVigemSupport)},
    {BACKEND_ID_HIDMAESTRO, "hifihedgehog", "HIDMaestro", false, true, true,
     BACKEND_LIFECYCLE_SUPPORTED, "", kHidMaestroSupport, std::size(kHidMaestroSupport)},
    {BACKEND_ID_UINPUT, "Linux uinput", "uinput", true, true, true, BACKEND_LIFECYCLE_SUPPORTED, "",
     kUinputSupport, std::size(kUinputSupport), true},
    {BACKEND_ID_MAC_HID, "Apple IOHIDUserDevice", "macOS virtual HID", false, false, true,
     BACKEND_LIFECYCLE_SUPPORTED, "", kMacHidSupport, std::size(kMacHidSupport)},
    {BACKEND_ID_NONE, "", "None", false, false, true, BACKEND_LIFECYCLE_SUPPORTED, "",
     kMacHidSupport, std::size(kMacHidSupport)},
};

void appendNullable(std::string& json, const char* value) {
    if (value == nullptr || *value == '\0') {
        json += "null";
        return;
    }
    json += '\"';
    json += value;
    json += '\"';
}

void appendExtButtons(std::string& json, uint32_t bits) {
    json += '[';
    bool first = true;
    for (const auto& button : EXT_BUTTON_NAMES) {
        if ((bits & button.bit) == 0) continue;
        if (!first) json += ',';
        first = false;
        json += '\"';
        json += button.name;
        json += '\"';
    }
    json += ']';
}

void appendSubmitLatency(std::string& json, const SubmitPathFacts& f) {
    const LatencyCost cost = estimateCost(f);
    const LatencyTier tier = tierForScore(cost.score);

    json += "{\"tier\":\"";
    json += latencyTierName(tier);
    json += "\",\"rank\":";
    json += std::to_string(latencyTierRank(tier));
    json += ",\"score\":";
    json += std::to_string(cost.score);
    json += ",\"nominalUs\":";
    json += std::to_string(cost.nominalUs);
    json += ",\"tailUs\":";
    json += std::to_string(cost.tailUs);
    json += ",\"submitPath\":\"";
    json += submitPathName(f);
    json += "\",\"facts\":{\"kernelCrossings\":";
    json += std::to_string(f.kernelCrossings);
    json += ",\"threadWakeups\":";
    json += std::to_string(f.threadWakeups);
    json += ",\"brokerHops\":";
    json += std::to_string(f.brokerHops);
    json += ",\"managedRuntime\":";
    json += f.managedRuntime ? "true" : "false";
    json += ",\"pollIntervalUs\":";
    json += std::to_string(f.pollIntervalUs);
    json += "}}";
}

} // namespace

const BackendDescriptor* backendDescriptorById(const std::string& id) {
    for (const auto& d : kBackends) {
        if (id == d.id) return &d;
    }
    return nullptr;
}

const char* driverVersionState(const std::string& driverVersion,
                               const std::string& bundledVersion) {
    if (driverVersion.empty() || bundledVersion.empty()) return DRIVER_VERSION_STATE_UNKNOWN;
    const int c = compareDottedVersion(driverVersion, bundledVersion);
    if (c < 0) return DRIVER_VERSION_STATE_OUTDATED;
    if (c > 0) return DRIVER_VERSION_STATE_NEWER;
    return DRIVER_VERSION_STATE_CURRENT;
}

bool backendCanCarryAudio(const BackendDescriptor& d) {
    for (size_t i = 0; i < d.supportCount; ++i) {
        if (d.support[i].mic || d.support[i].speaker) return true;
    }
    return false;
}

std::string buildBackendsJson(const std::vector<BackendRuntimeStatus>& statuses,
                              bool controllerAudio) {
    std::string json = "[";
    bool first = true;
    for (const auto& st : statuses) {
        const BackendDescriptor* d = backendDescriptorById(st.id);
        if (d == nullptr) continue; // unknown id: nothing to advertise
        if (!first) json += ',';
        first = false;

        json += "{\"id\":\"";
        json += d->id;
        json += "\",\"vendor\":\"";
        json += d->vendor;
        json += "\",\"displayName\":\"";
        json += d->displayName;
        json += "\",\"kernelMode\":";
        json += d->kernelMode ? "true" : "false";
        json += ",\"audio\":";
        json += (controllerAudio && backendCanCarryAudio(*d)) ? "true" : "false";
        json += ",\"available\":";
        json += st.available ? "true" : "false";
        json += ",\"errorCode\":";
        appendNullable(json, st.errorCode.c_str());
        json += ",\"lifecycle\":\"";
        json += d->lifecycle;
        json += "\",\"eolDate\":";
        appendNullable(json, d->eolDate);
        json += ",\"driverVersion\":";
        appendNullable(json, st.driverVersion.c_str());
        json += ",\"bundledVersion\":";
        appendNullable(json, st.bundledVersion.c_str());
        json += ",\"versionState\":\"";
        json += driverVersionState(st.driverVersion, st.bundledVersion);
        json += "\",\"restartPending\":";
        json += st.restartPending ? "true" : "false";
        json += ",\"runningDriverVersion\":";
        appendNullable(json, st.runningDriverVersion.c_str());
        json += ",\"upgradeRequired\":";
        json += st.upgradeRequired ? "true" : "false";
        json += ",\"controllers\":[";
        for (size_t i = 0; i < d->supportCount; ++i) {
            if (i != 0) json += ',';
            const BackendControllerSupport& cs = d->support[i];
            const LatencyTier tier = tierForScore(estimateCost(cs.facts).score);
            json += "{\"type\":";
            json += std::to_string(cs.controllerType);
            json += ",\"name\":\"";
            json += controllerTypeName(cs.controllerType);
            json += "\",\"latency\":\"";
            json += latencyTierName(tier);
            json += "\",\"latencyRank\":";
            json += std::to_string(latencyTierRank(tier));
            json += ",\"motion\":";
            json += cs.motion ? "true" : "false";
            json += ",\"touchpad\":";
            json += cs.touchpad ? "true" : "false";
            json += ",\"lightbar\":";
            json += cs.lightbar ? "true" : "false";
            json += ",\"triggerEffects\":";
            json += cs.triggerEffects ? "true" : "false";
            json += ",\"playerLeds\":";
            json += cs.playerLeds ? "true" : "false";
            json += ",\"mic\":";
            json += cs.mic ? "true" : "false";
            json += ",\"speaker\":";
            json += cs.speaker ? "true" : "false";
            json += ",\"hapticAudio\":";
            json += cs.hapticAudio ? "true" : "false";
            json += ",\"extendedButtons\":";
            appendExtButtons(json, cs.extButtons);
            json += ",\"motionRequires\":";
            appendNullable(json, cs.motionRequires);
            json += ",\"submitLatency\":";
            appendSubmitLatency(json, cs.facts);
            json += '}';
        }
        json += "]}";
    }
    json += ']';
    return json;
}

CatalogBackendTraits deriveCatalogTraits(const std::vector<BackendRuntimeStatus>& statuses) {
    CatalogBackendTraits t;
    bool mouseAllRequireBus = true;
    bool anyMouseBackend = false;

    struct TypeAccum {
        bool seenAvailable = false;
        bool hasMotion = false;
        bool motionFromSupported = false;
        bool motionUnrestricted = false;
        std::string motionRequires;
        bool touchpad = false;
        bool lightbar = false;
        bool triggerEffects = false;
        bool playerLeds = false;
        bool mic = false;
        bool speaker = false;
        bool hapticAudio = false;
        uint32_t extButtons = 0;
        bool offered = false;
    };
    TypeAccum perType[CONTROLLER_TYPE_COUNT];

    for (const auto& st : statuses) {
        const BackendDescriptor* d = backendDescriptorById(st.id);
        if (d == nullptr) continue;
        if (d->mouseControl) {
            anyMouseBackend = true;
            mouseAllRequireBus = mouseAllRequireBus && d->mouseRequiresBus;
        }
        t.mouseControlSupported = t.mouseControlSupported || d->mouseControl;
        t.rumbleSupported = t.rumbleSupported || d->rumble;
        for (size_t i = 0; i < d->supportCount; ++i) {
            const uint8_t ct = d->support[i].controllerType;
            if (ct < CONTROLLER_TYPE_COUNT && st.available) { perType[ct].seenAvailable = true; }
        }
    }
    t.mouseControlRequiresBus = anyMouseBackend && mouseAllRequireBus;

    for (const auto& st : statuses) {
        const BackendDescriptor* d = backendDescriptorById(st.id);
        if (d == nullptr) continue;
        const bool isSupportedLifecycle = std::strcmp(d->lifecycle, BACKEND_LIFECYCLE_EOL) != 0;

        for (size_t i = 0; i < d->supportCount; ++i) {
            const BackendControllerSupport& cs = d->support[i];
            if (cs.controllerType >= CONTROLLER_TYPE_COUNT) continue;
            TypeAccum& acc = perType[cs.controllerType];
            // When any backend supporting this controller type is available,
            // derive the type's traits strictly from available backends so an
            // unavailable backend never shadows a live one.
            if (acc.seenAvailable && !st.available) continue;

            acc.offered = true;
            acc.touchpad = acc.touchpad || cs.touchpad;
            acc.lightbar = acc.lightbar || cs.lightbar;
            acc.triggerEffects = acc.triggerEffects || cs.triggerEffects;
            acc.playerLeds = acc.playerLeds || cs.playerLeds;
            acc.mic = acc.mic || cs.mic;
            acc.speaker = acc.speaker || cs.speaker;
            acc.hapticAudio = acc.hapticAudio || cs.hapticAudio;
            acc.extButtons |= cs.extButtons;

            if (cs.motion) {
                const bool unrestricted =
                    (cs.motionRequires == nullptr || cs.motionRequires[0] == '\0');
                if (!acc.hasMotion) {
                    acc.hasMotion = true;
                    acc.motionUnrestricted = unrestricted;
                    acc.motionFromSupported = isSupportedLifecycle;
                    acc.motionRequires = unrestricted ? std::string() : cs.motionRequires;
                } else if (unrestricted) {
                    acc.motionUnrestricted = true;
                    acc.motionRequires.clear();
                } else if (!acc.motionUnrestricted && !acc.motionFromSupported &&
                           isSupportedLifecycle) {
                    acc.motionFromSupported = true;
                    acc.motionRequires = cs.motionRequires;
                }
            }
        }
    }

    const TypeAccum& xbox = perType[CONTROLLER_TYPE_XBOX];
    t.offersXbox = xbox.offered;
    t.xboxExtButtons = xbox.extButtons;

    const TypeAccum& ds4 = perType[CONTROLLER_TYPE_PLAYSTATION];
    t.offersDS4 = ds4.offered;
    t.ds4MotionSupported = ds4.hasMotion;
    t.ds4MotionRequires = ds4.motionRequires;
    t.ds4TouchpadSupported = ds4.touchpad;
    t.ds4LightbarSupported = ds4.lightbar;
    t.ds4MicSupported = ds4.mic;
    t.ds4SpeakerSupported = ds4.speaker;
    t.ds4ExtButtons = ds4.extButtons;

    const TypeAccum& ds5 = perType[CONTROLLER_TYPE_DUALSENSE];
    t.offersDualSense = ds5.offered;
    t.dualsenseMotionSupported = ds5.hasMotion;
    t.dualsenseMotionRequires = ds5.motionRequires;
    t.dualsenseTouchpadSupported = ds5.touchpad;
    t.dualsenseLightbarSupported = ds5.lightbar;
    t.dualsenseTriggerEffectsSupported = ds5.triggerEffects;
    t.dualsensePlayerLedsSupported = ds5.playerLeds;
    t.dualsenseMicSupported = ds5.mic;
    t.dualsenseSpeakerSupported = ds5.speaker;
    t.dualsenseHapticAudioSupported = ds5.hapticAudio;
    t.dualsenseExtButtons = ds5.extButtons;

    const TypeAccum& sw = perType[CONTROLLER_TYPE_SWITCHPRO];
    t.offersSwitchPro = sw.offered;
    t.switchProMotionSupported = sw.hasMotion;
    t.switchProMotionRequires = sw.motionRequires;
    t.switchProPlayerLedsSupported = sw.playerLeds;
    t.switchProExtButtons = sw.extButtons;

    const TypeAccum& edge = perType[CONTROLLER_TYPE_DUALSENSE_EDGE];
    t.offersDualSenseEdge = edge.offered;
    t.dualsenseEdgeMotionSupported = edge.hasMotion;
    t.dualsenseEdgeMotionRequires = edge.motionRequires;
    t.dualsenseEdgeTouchpadSupported = edge.touchpad;
    t.dualsenseEdgeLightbarSupported = edge.lightbar;
    t.dualsenseEdgeTriggerEffectsSupported = edge.triggerEffects;
    t.dualsenseEdgePlayerLedsSupported = edge.playerLeds;
    t.dualsenseEdgeMicSupported = edge.mic;
    t.dualsenseEdgeSpeakerSupported = edge.speaker;
    t.dualsenseEdgeHapticAudioSupported = edge.hapticAudio;
    t.dualsenseEdgeExtButtons = edge.extButtons;

    return t;
}

} // namespace satellite
