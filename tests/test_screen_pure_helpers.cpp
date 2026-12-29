// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic < 1 ms unit tests for HostCapabilityResolver, CastTargetEnricher,
// and CastMetaChannel JSON codec.

#include "core/cast/cast_meta_channel.h"
#include "core/ipv4_util.h"
#include "core/screen/cast_target_enricher.h"
#include "core/screen/host_capability_resolver.h"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

void testHostCapabilityResolver() {
    CapabilityResolverInputs in;
    in.platform = HostPlatform::Windows;
    in.windowsBuild = WIN11_24H2_BUILD;
    in.pictureReason = PictureReason::None;
    in.soundReason = SoundReason::None;
    in.soundFailure = SoundReason::None;
    in.rawHostScreen.width = 1920U;
    in.rawHostScreen.height = 1080U;
    in.rawHostScreen.refreshHz = 60U;
    in.rawHostScreen.encoders[0] = HostEncoder{VideoCodec::H264, 3840U, 2160U, false, false};
    in.rawHostScreen.encoderCount = 1U;
    in.hostScreen = in.rawHostScreen;
    in.physicalScreenWidth = 1920U;
    in.physicalScreenHeight = 1080U;
    in.physicalScreenRefreshHz = 60U;
    in.encoderName = "NVENC";
    in.virtualDisplayDriver.id = VirtualDisplayDriverId::Satellite;
    in.virtualDisplayDriver.installed = true;
    in.virtualDisplayDriver.inDriverEncode = false;
    in.virtualDisplayDriver.maxRefreshHz = 240U;
    in.virtualDisplayDriver.maxDisplays = 4U;
    in.hasVirtualDisplayPool = true;
    in.poolMaxVirtualDisplays = 4U;
    in.hdr10Supported = true;
    in.blankPhysicalSupported = true;
    in.soundVirtualSinkSupported = true;
    in.soundVirtualSinkAvailable = true;
    in.configuredDisplayStrategy = DisplayStrategy::Auto;
    in.configuredMatchClientMode = true;

    DisplayStrategyDecision dd{};
    SoundStrategyDecision sd{};
    recomputeStrategyDecisions(in, dd, sd);
    CHECK(isVirtualDisplayStrategy(dd.active));
    CHECK(sd.active == SoundStrategy::VirtualSink);

    // Per-viewer Physical override honored when owner is Auto.
    CHECK(effectiveDisplayStrategyFor(in, DisplayStrategyPreference::Physical) ==
          DisplayStrategy::PhysicalMirror);
    // Owner pinning PhysicalMirror overrides per-viewer Virtual preference.
    CapabilityResolverInputs pinned = in;
    pinned.configuredDisplayStrategy = DisplayStrategy::PhysicalMirror;
    CHECK(effectiveDisplayStrategyFor(pinned, DisplayStrategyPreference::Virtual) ==
          DisplayStrategy::PhysicalMirror);

    // Virtual match-client-mode expands envelope to encoder max & VDD maxRefreshHz.
    const HostScreen virtEnv = effectiveHostScreenFor(in, DisplayStrategy::VirtualCapture);
    CHECK(virtEnv.width == 3840U && virtEnv.height == 2160U);
    CHECK(virtEnv.refreshHz == 240U && virtEnv.virtualRefreshHz == 240U);

    // HostMediaCapabilities reports liveReconfigureSupported & virtual max dimensions.
    const satellite::HostMediaCapabilities caps = buildHostMediaCapabilities(in, dd, sd);
    CHECK(caps.screen.liveReconfigureSupported);
    CHECK(caps.screen.virtualDisplayMaxWidth == 3840U);
    CHECK(caps.screen.virtualDisplayMaxRefreshHz == 240U);
    CHECK(caps.sound.strategyActive == SoundStrategy::VirtualSink);
}

void testCastTargetEnricher() {
    CHECK(classifyCastTier("Chromecast with Google TV") == "android-tv");
    CHECK(classifyCastTier("NVIDIA SHIELD Android TV") == "android-tv");
    CHECK(classifyCastTier("Google Nest Mini") == "audio-only");
    CHECK(classifyCastTier("Chromecast Ultra") == "cast-os");

    CastDevice tv1;
    tv1.ref = 1U;
    tv1.model = "Chromecast with Google TV";
    tv1.addresses = {satellite::parseIPv4Nbo("192.168.1.50")};

    CastDevice tv2;
    tv2.ref = 2U;
    tv2.model = "Chromecast Ultra";
    tv2.addresses = {satellite::parseIPv4Nbo("192.168.1.60")};

    std::vector<CastDevice> devices = {tv1, tv2};
    std::vector<ActiveSessionEndpoint> sessions = {{"dev-online", "Old Name", "192.168.1.50"}};
    PairedDevice p1{};
    p1.id = "dev-online";
    p1.name = "Living Room Dish";
    p1.platform = "android-tv";
    PairedDevice p2{};
    p2.id = "dev-offline";
    p2.name = "Bedroom TV";
    p2.platform = "tvos";
    p2.lastIP = "192.168.1.60";
    std::vector<PairedDevice> paired = {p1, p2};

    enrichCastDevices(devices, sessions, paired);
    CHECK(devices[0].capabilityTier == "android-tv");
    const auto& dish0 = devices[0].nativeDish;
    CHECK(dish0.has_value());
    if (dish0.has_value()) {
        CHECK(dish0->online);
        CHECK(dish0->name == "Living Room Dish");
        CHECK(dish0->platform == "android-tv");
    }

    CHECK(devices[1].capabilityTier == "cast-os");
    const auto& dish1 = devices[1].nativeDish;
    CHECK(dish1.has_value());
    if (dish1.has_value()) {
        CHECK(!dish1->online);
        CHECK(dish1->deviceId == "dev-offline");
    }
}

void testCastMetaChannelCodec() {
    const auto pong =
        satellite::cast::handleCastMetaInboundPing(R"({"t":"ping","id":42,"t0":1000})", 1005ULL);
    CHECK(pong.has_value());
    if (pong) {
        CHECK(pong->find("\"pong\"") != std::string::npos);
        CHECK(pong->find("42") != std::string::npos);
    }
    CHECK(!satellite::cast::handleCastMetaInboundPing("not json", 1005ULL).has_value());
    CHECK(!satellite::cast::handleCastMetaInboundPing(R"({"t":"other"})", 1005ULL).has_value());
    // Depth-guard check: deeply nested (> JSON_MAX_DEPTH) payload is rejected safely.
    const std::string deep = std::string(40U, '[') + std::string(40U, ']');
    CHECK(!satellite::cast::handleCastMetaInboundPing(deep, 1005ULL).has_value());

    const std::string timing = satellite::cast::encodeCastMetaFrameTiming(12345ULL, 90000U);
    CHECK(timing.find("\"frame\"") != std::string::npos);
    CHECK(timing.find("90000") != std::string::npos);
}

} // namespace

int main() {
    try {
        testHostCapabilityResolver();
        testCastTargetEnricher();
        testCastMetaChannelCodec();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_screen_pure_helpers: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
