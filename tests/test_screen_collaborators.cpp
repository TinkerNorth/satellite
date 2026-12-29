// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic < 1 ms unit tests for ScreenService collaborators:
// ScreenLibraryCatalog, PhysicalBlankingCoordinator, ScreenProjectionBuilder,
// ScreenLaneCoordinator, and ExternalMediaBridge.

#include "app/external_media_bridge.h"
#include "app/physical_blanking_coordinator.h"
#include "app/screen_lane_coordinator.h"
#include "app/screen_library_catalog.h"
#include "app/screen_projection_builder.h"
#include "core/screen/screen_domain.h"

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

class FakeAppsPort final : public IAppsPort {
  public:
    std::vector<FoundApp> list() override { return {}; }
    std::optional<int64_t> start(const std::string&) override { return std::nullopt; }
    void bringForward(const std::string&) override {}
    AppCloseAttempt askToClose(const std::string&, bool) override { return AppCloseAttempt{}; }
    void cancelStart(const std::string&, bool) override {}
    void setChangeCallback(std::function<void()>) override {}
    uint64_t catalogVersion() const override { return 99ULL; }
};

class FakePicturePort final : public IPicturePort {
  public:
    PictureSupport support() override { return {}; }
    PictureStartResult start(const PictureStart&, IPictureSink&) override { return {}; }
    void orderChanged() noexcept override { ++orderChanges; }
    void stop() override {}
    void setChangeCallback(std::function<void()>) override {}
    bool restorePhysicalDisplays() override {
        ++restores;
        return true;
    }
    int orderChanges = 0;
    int restores = 0;
};

class FakeTopoPort final : public IDisplayTopologyPort {
  public:
    std::vector<DisplayDescriptor> listDisplays() override { return {}; }
    bool supportsBlankingPhysical() const noexcept override { return true; }
    bool blankPhysicalMonitors(const std::string&, std::string&) override {
        blanked = true;
        return true;
    }
    bool restorePhysicalMonitors(std::string&) override {
        ++restores;
        blanked = false;
        return true;
    }
    bool physicalMonitorsBlanked() const noexcept override { return blanked; }
    bool recoverFromDirtyJournalOnStartup(std::string&) override { return true; }
    bool blanked = true;
    int restores = 0;
};

class FakeExternalSink final : public IExternalMediaSink {
  public:
    void onExternalVideoFrame(const EncodedPicture&) noexcept override {}
    void onExternalAudioPcm5ms(const float*, size_t) noexcept override {}
};

void testScreenLibraryCatalog() {
    FakeAppsPort port;
    ScreenLibraryCatalog catalog(port);
    CHECK(catalog.catalogVersion() == 99ULL);

    FoundApp steam;
    steam.id = "steam:bigpicture";
    steam.kind = "steamBigPicture";
    steam.name = "Steam Big Picture";
    steam.running = false;
    FoundApp game;
    game.id = "steam:440";
    game.kind = "game";
    game.name = "TF2";

    std::vector<FoundApp> lib = {steam, game};
    ScreenLibraryCatalog::ensureDesktopEntry(lib);
    CHECK(lib.size() == 3U && lib[0].id == DESKTOP_APP_ID);

    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    const auto commit =
        catalog.commitRefreshLocked({steam}, lib, OnGameExit::Desktop, 0ULL, domain);
    CHECK(commit.leftOut == 0U);
    CHECK(ScreenLibraryCatalog::findLauncherApp(catalog.table()).has_value());

    // Promote library-only game into the active AppTable!
    CHECK(!catalog.findLocked("steam:440").has_value());
    catalog.promoteLibraryAppLocked("steam:440", domain);
    CHECK(catalog.findLocked("steam:440").has_value());
}

void testPhysicalBlankingCoordinator() {
    PhysicalBlankingCoordinator coord(15'000);
    coord.beginPendingLocked(1'000);
    CHECK(coord.pendingLocked());
    CHECK(coord.remainingMsLocked(6'000) == 10'000);
    // Timeout expires -> tickLocked returns true for rollback.
    CHECK(!coord.tickLocked(10'000));
    CHECK(coord.tickLocked(16'001));

    FakePicturePort pic;
    FakeTopoPort topo;
    int onPortCalls = 0;
    const auto res = PhysicalBlankingCoordinator::runRestoreOffLock(
        pic, topo, [&](const std::function<void()>& fn) {
            ++onPortCalls;
            fn();
        });
    CHECK(res.picOk && res.topoOk && !res.stillBlanked);
    CHECK(pic.restores == 1 && topo.restores == 1 && onPortCalls == 2);
}

void testExternalMediaBridgeAndTelemetryHelper() {
    ExternalMediaBridge bridge;
    ScreenEpoch epoch;
    ScreenDomain domain(epoch);
    FakeExternalSink sink;
    FakePicturePort pic;

    ExternalMediaRequest req;
    req.video.codec = VideoCodec::H264;
    req.video.width = 1920U;
    req.video.height = 1080U;
    req.video.fps = 60U;
    req.audioChannels = 6U;
    req.initialBitrateBps = 30'000'000ULL;

    (void)bridge.startLocked(req, &sink, "primary", 1000ULL, domain);
    CHECK(bridge.hasActiveLocked());
    CHECK(domain.findStream(GAMESTREAM_ATTACHMENT_ID) != nullptr);

    bool needsKf = false;
    req.initialBitrateBps = 40'000'000ULL;
    CHECK(bridge.updateLocked(req, needsKf));
    CHECK(needsKf);

    bridge.requestKeyframe(pic);
    CHECK(pic.orderChanges == 1);

    CHECK(bridge.tryActivatePictureLocked(bridge.generationLocked(), false, 40'000'000ULL, 60U,
                                          STREAM_MAX_FRAME_BYTES));
    bridge.onPictureDetachedLocked();
    (void)bridge.stopLocked(domain);
    CHECK(!bridge.hasActiveLocked());
    CHECK(domain.findStream(GAMESTREAM_ATTACHMENT_ID) == nullptr);

    // Shared readLaneTelemetry reads exact atomic counters consistently.
    LaneSetup ls{};
    ls.streamId = 0xC0000010U;
    ls.cipher = MediaCipher::ChaCha20Poly1305;
    ScreenLane lane(ls);
    lane.status.opened.store(true, std::memory_order_relaxed);
    lane.status.encodeUs.store(1450U, std::memory_order_relaxed);
    lane.status.roundTripUs.store(2200U, std::memory_order_relaxed);
    lane.status.lossMeasured.store(true, std::memory_order_relaxed);
    lane.status.lossPerMillion.store(500U, std::memory_order_relaxed);
    const LaneTelemetrySample sample = readLaneTelemetry(lane, ScreenClock::now());
    CHECK(sample.opened);
    CHECK(sample.encodeUs == 1450U);
    CHECK(sample.roundTripUs == 2200U);
    CHECK(sample.lossPerMillion.has_value() && *sample.lossPerMillion == 500U);
}

} // namespace

int main() {
    try {
        testScreenLibraryCatalog();
        testPhysicalBlankingCoordinator();
        testExternalMediaBridgeAndTelemetryHelper();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_screen_collaborators: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
