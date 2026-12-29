// SPDX-License-Identifier: LGPL-3.0-or-later

// GET /api/catalog builder: the static-per-version, localized description of
// what this satellite can create (controller types) and do (host features).
// Pure: callers load locale files and probe the backend; everything here is
// string-in/string-out so it unit tests without platform code.
#pragma once

#include "controller_db.h"
#include "core/json.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/stream_params.h"
#include "types.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace satellite {

// Catalog schema version, bumped when the /api/catalog payload shape evolves in a
// way clients may branch on (distinct from protocolVersion / serverVersion). v2
// offers more types than the legacy two + per-type `emulates` hints; a response
// WITHOUT this field is the legacy v1 catalog (xbox360 + ds4, no emulates). Additive
// within protocolVersion 1: a client reads an absent field as 1.
inline constexpr int kCatalogVersion = 2;

// Locale set kept in lockstep with dish-android; index 0 is the fallback.
inline const std::vector<std::string>& catalogLocales() {
    static const std::vector<std::string> locales = {"en", "es", "fr", "de", "bs", "pt-BR"};
    return locales;
}

// Resolve an Accept-Language header against catalogLocales(): tags ordered by
// q-value, exact match (case-insensitive) first, then primary-subtag match
// ("de-AT" to "de"), fallback "en".
std::string resolveCatalogLocale(const std::string& acceptLanguage);

// Static facts about the backend that shape the catalog. Derived from the
// backend's identity, NOT its live health (the catalog only changes on server
// upgrade).
struct CatalogBackendTraits {
    bool ds4MotionSupported = false;
    std::string ds4MotionRequires; // structured code, e.g. "vigembus>=1.17"; "" = none
    bool ds4TouchpadSupported = false;
    bool ds4LightbarSupported = false;
    // Controller audio: the pad's OWN speaker/headset and microphone endpoints,
    // present only on the Sony types and only via a backend that can
    // materialize a composite (USB-audio) persona.
    bool ds4MicSupported = false;
    bool ds4SpeakerSupported = false;
    // DualSense and Switch Pro carry their own motion/touchpad/lightbar fields:
    // with multiple backends per host the preferred materializer (and so the
    // requires code) can differ per type, e.g. ds4 via ViGEm but dualsense via
    // HIDMaestro on the same Windows host.
    bool dualsenseMotionSupported = false;
    std::string dualsenseMotionRequires;
    bool dualsenseTouchpadSupported = false;
    bool dualsenseLightbarSupported = false;
    bool dualsenseTriggerEffectsSupported = false;
    bool dualsensePlayerLedsSupported = false;
    bool dualsenseMicSupported = false;
    bool dualsenseSpeakerSupported = false;
    bool dualsenseHapticAudioSupported = false;
    bool switchProMotionSupported = false;
    std::string switchProMotionRequires;
    bool switchProPlayerLedsSupported = false;
    // The EXT_BUTTON_* bits each type's preferred materializer renders.
    uint32_t xboxExtButtons = 0;
    uint32_t ds4ExtButtons = 0;
    uint32_t dualsenseExtButtons = 0;
    uint32_t switchProExtButtons = 0;
    // The DualSense Edge carries the DualSense's fields, from its own
    // preferred materializer.
    bool dualsenseEdgeMotionSupported = false;
    std::string dualsenseEdgeMotionRequires;
    bool dualsenseEdgeTouchpadSupported = false;
    bool dualsenseEdgeLightbarSupported = false;
    bool dualsenseEdgeTriggerEffectsSupported = false;
    bool dualsenseEdgePlayerLedsSupported = false;
    bool dualsenseEdgeMicSupported = false;
    bool dualsenseEdgeSpeakerSupported = false;
    bool dualsenseEdgeHapticAudioSupported = false;
    uint32_t dualsenseEdgeExtButtons = 0;
    bool mouseControlSupported = false;
    // True when pointer injection shares the gamepad virtual-device bus
    // (Linux /dev/uinput), false when OS pointer injection works without a
    // gamepad driver (Windows SendInput).
    bool mouseControlRequiresBus = false;
    // rumble is RECEIVE (host streams rumble back); keyboardControl is SEND
    // (host injects keystrokes). A backend reports what it can't do so the
    // client gates instead of assuming.
    bool rumbleSupported = false;
    bool keyboardControlSupported = false;
    // Which controller types this backend materializes. The catalog offering and
    // the invalidType apply gate stay in lockstep with these (ViGEm has no
    // DualSense/Switch target; macOS has no DualSense codec yet).
    bool offersXbox = false;
    bool offersDS4 = false;
    bool offersDualSense = false;
    bool offersSwitchPro = false;
    bool offersDualSenseEdge = false;
};

// Localized string lookup: the locale's flat web/lang JSON first, then the `en`
// catalog, then the key itself (a visible missing-string marker; the CI
// completeness gate keeps it out of releases).
std::string catalogString(const std::string& langJson, const std::string& enJson,
                          const std::string& key);

// The full /api/catalog response body. `langJson`/`enJson` are the raw contents
// of the resolved locale's and English's web/lang files; `controllers` is the
// active controller database, which the `emulates.usb` lists are read from.
std::string buildCatalogJson(const std::string& locale, const std::string& langJson,
                             const std::string& enJson, const std::string& serverVersion,
                             const CatalogBackendTraits& traits, const ControllerDb& controllers,
                             const HostMediaSupport& media = {});

// A type's `emulates.usb`: of the ids the type stands for, in that order, the
// ones a record of the type's physical twin family carries. Records can drop
// an id from the list, never add one. Empty for an unknown slug.
std::vector<std::string> catalogEmulatedUsb(const std::string& slug,
                                            const ControllerDb& controllers);

// Additive D-95 screen and sound strategy capability inventory attached to
// GET /api/server/capabilities under host.screen and host.sound.
struct HostScreenCapabilities {
    screen::DisplayStrategy strategyConfigured = screen::DisplayStrategy::Auto;
    screen::DisplayStrategy strategyActive = screen::DisplayStrategy::PhysicalMirror;
    std::array<screen::StrategyOptionStatus, 4> strategies{};
    screen::VirtualDisplayDriverInfo virtualDisplayDriver;
    screen::HdrMode hdrMode = screen::HdrMode::Auto;
    bool hdr10Supported = false;
    bool matchClientMode = true;
    screen::RefreshMultiplier refreshMultiplier = screen::RefreshMultiplier::X2;
    bool blankPhysicalSupported = false;
    bool blankPhysicalEnabled = false;
    std::string encoderName;
    bool softwareEncoder = false;
    std::vector<screen::DisplayDescriptor> displays;
    // Additive D-103 dynamically probed encoder and display ceiling inventory.
    std::vector<screen::HostEncoder> encoders;
    uint32_t virtualDisplayMaxWidth = 0U;
    uint32_t virtualDisplayMaxHeight = 0U;
    uint32_t virtualDisplayMaxRefreshHz = 0U;
    uint32_t physicalMaxRefreshHz = 0U;
    bool liveReconfigureSupported = true;
};

struct HostSoundCapabilities {
    screen::SoundStrategy strategyConfigured = screen::SoundStrategy::Auto;
    screen::SoundStrategy strategyActive = screen::SoundStrategy::LoopbackShared;
    std::array<screen::StrategyOptionStatus, 3> strategies{};
    double periodMs = 5.0;
};

struct HostMediaCapabilities {
    HostScreenCapabilities screen;
    HostSoundCapabilities sound;
};

// The /api/server/capabilities `host` block, readable pre-pairing. `supported`
// mirrors the catalog hostFeatures; `available` reflects live pointer/rumble
// availability (decoupling OS pointer injection from gamepad bus availability
// when `mouseControlRequiresBus == false`) and the host's `allowMouseControl`
// switch. `screen` and `sound` come from `media` and share the `allowScreen`
// switch: the PC's sound travels with its screen. When `mediaCaps` is non-null,
// the additive D-95 strategy/display/HDR/sound fields are attached as well.
JsonOut buildHostBlockJsonObj(const CatalogBackendTraits& traits, bool backendAvailable,
                              bool allowMouseControl = true, const HostMediaSupport& media = {},
                              bool allowScreen = false,
                              const HostMediaCapabilities* mediaCaps = nullptr);
std::string buildHostBlockJson(const CatalogBackendTraits& traits, bool backendAvailable,
                               bool allowMouseControl = true, const HostMediaSupport& media = {},
                               bool allowScreen = false,
                               const HostMediaCapabilities* mediaCaps = nullptr);

// Catalog ETag: content varies by server version, locale and the active
// controller database's dbVersion.
std::string catalogETag(const std::string& serverVersion, const std::string& locale,
                        long dbVersion);

// Slugs of the types the catalog serves images for, in catalog-id order.
const std::vector<std::string>& catalogImageSlugs();

// Keys buildCatalogJson resolves per locale file; the CI completeness gate
// asserts every locale defines all of them.
const std::vector<std::string>& catalogStringKeys();

} // namespace satellite
