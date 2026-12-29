// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic fast unit tests for PicturePipelineSupervisor via narrow IPictureSupervisorHost.

#include "app/picture_pipeline_supervisor.h"
#include "app/supervisor_host.h"
#include "net/screen_lane.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::screen;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(x) check((x), #x, __LINE__)

class FakePicturePort final : public IPicturePort {
  public:
    PictureSupport support() override { return {}; }
    PictureStartResult start(const PictureStart& what, IPictureSink&) override {
        ++startCalls;
        lastStart = what;
        if (!allowStart) {
            return {false, PictureStage::Encode, PictureReason::NoEncoder, "no enc", -2};
        }
        return {true, PictureStage::Capture, PictureReason::None, {}, 0, what.displayStrategy};
    }
    PictureStartResult reconfigure(const PictureStart& what, IPictureSink&) override {
        ++reconfigureCalls;
        lastReconfigure = what;
        if (!allowReconfigure) {
            return {false, PictureStage::Encode, PictureReason::GraphicsFailed, "reconf fail", -3};
        }
        return {true, PictureStage::Capture, PictureReason::None, {}, 0, what.displayStrategy};
    }
    void orderChanged() noexcept override {}
    void stop() override { ++stopCalls; }
    void setChangeCallback(std::function<void()>) override {}
    bool restorePhysicalDisplays() override {
        events.push_back("picture.restorePhysicalDisplays");
        return true;
    }

    bool allowStart = true;
    bool allowReconfigure = true;
    int startCalls = 0;
    int reconfigureCalls = 0;
    int stopCalls = 0;
    PictureStart lastStart{};
    PictureStart lastReconfigure{};
    std::vector<std::string> events;
};

class FakeTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit FakeTopologyPort(std::vector<std::string>& log) : events(log) {}

    std::vector<DisplayDescriptor> listDisplays() override { return {}; }
    bool supportsBlankingPhysical() const noexcept override { return true; }
    bool blankPhysicalMonitors(const std::string&, std::string&) override {
        events.push_back("topology.blank");
        if (lastVirtualFramesDelivered == 0ULL) { return false; }
        blanked = true;
        return true;
    }
    bool blankPhysicalMonitorsList(const std::vector<std::string>& ids, std::string& err) override {
        return blankPhysicalMonitors(ids.empty() ? std::string() : ids.front(), err);
    }
    bool restorePhysicalMonitors(std::string&) override {
        events.push_back("topology.restorePhysicalMonitors");
        blanked = false;
        return true;
    }
    bool restorePhysicalMonitorsEx(std::string& err, bool) override {
        return restorePhysicalMonitors(err);
    }
    bool physicalMonitorsBlanked() const noexcept override { return blanked; }
    bool recoverFromDirtyJournalOnStartup(std::string&) override { return true; }
    void setVirtualFramesDelivered(uint64_t frames) noexcept override {
        lastVirtualFramesDelivered = frames;
        if (framesHistoryCount < framesHistory.size()) {
            framesHistory[framesHistoryCount++] = frames;
        }
    }

    std::vector<std::string>& events;
    bool blanked = true;
    uint64_t lastVirtualFramesDelivered = 0ULL;
    std::array<uint64_t, 64> framesHistory{};
    size_t framesHistoryCount = 0U;
};

class FakeVddPool final : public IVirtualDisplayPool {
  public:
    explicit FakeVddPool(std::vector<std::string>& log) : events(log) {}

    VirtualDisplayDriverInfo probeDriver() override { return {}; }
    uint32_t maxDisplays() const noexcept override { return 4U; }
    VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                 VirtualDisplayHandleInfo& outInfo, std::string&) override {
        ++acquireCalls;
        if (!allowAcquire) { return INVALID_VIRTUAL_DISPLAY_HANDLE; }
        const VirtualDisplayHandle h = nextHandle++;
        outInfo.handle = h;
        outInfo.displayId = "disp:virt-" + std::to_string(h);
        outInfo.width = spec.mode.width;
        outInfo.height = spec.mode.height;
        outInfo.refreshHz = spec.mode.virtualRefreshHz;
        outInfo.hdr10 = spec.hdr10;
        infos[h] = outInfo;
        return h;
    }
    bool updateMode(VirtualDisplayHandle, const VirtualDisplayAcquireSpec&,
                    VirtualDisplayHandleInfo&, std::string& err) override {
        ++updateModeCalls;
        if (!allowUpdateMode) {
            err = "mode change requires recreate";
            return false;
        }
        return true;
    }
    void release(VirtualDisplayHandle handle) override {
        events.push_back("vdd.release:" + std::to_string(handle));
        infos.erase(handle);
    }
    std::vector<VirtualDisplayHandleInfo> activeDisplays() const override {
        std::vector<VirtualDisplayHandleInfo> out;
        out.reserve(infos.size());
        for (const auto& [h, info] : infos) { out.push_back(info); }
        return out;
    }
    std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle handle) const override {
        if (const auto it = infos.find(handle); it != infos.end()) { return it->second; }
        return std::nullopt;
    }

    std::vector<std::string>& events;
    bool allowAcquire = true;
    bool allowUpdateMode = true;
    int acquireCalls = 0;
    int updateModeCalls = 0;
    VirtualDisplayHandle nextHandle = 10ULL;
    std::map<VirtualDisplayHandle, VirtualDisplayHandleInfo> infos;
};

class FakeKeepAwake final : public IKeepAwakePort {
  public:
    void hold(bool on) override {
        held = on;
        ++holdCalls;
    }
    bool held = false;
    int holdCalls = 0;
};

class FakeCaptureHub final : public IDisplayCaptureHub {
  public:
    bool start(const DisplayCaptureHubStart& spec, std::string&) override {
        started = true;
        info_.sourceId = spec.sourceId;
        return true;
    }
    void stop() noexcept override { started = false; }
    bool running() const noexcept override { return started; }
    uint64_t generation() const noexcept override { return info_.generation; }
    DisplayCaptureHubInfo info() const override { return info_; }
    void setCursorSink(ICursorSink* sink) noexcept override { lastCursorSink = sink; }
    uint64_t latestFrameSequence() const noexcept override { return 1ULL; }
    void* nativeHubPointer() noexcept override { return this; }

    bool started = false;
    DisplayCaptureHubInfo info_{};
    ICursorSink* lastCursorSink = nullptr;
};

struct FakePipeControl {
    PipelineReconfigureResult reconfigureResult = PipelineReconfigureResult::Applied;
    int reconfigureCalls = 0;
};

class FakeEncodePipeline final : public IEncodePipeline {
  public:
    explicit FakeEncodePipeline(std::shared_ptr<FakePipeControl> ctrl) : ctrl_(std::move(ctrl)) {}
    bool start(IDisplayCaptureHub&, const EncodePipelineStart& spec, IPictureSink&,
               std::string&) override {
        running_ = true;
        lastBps = spec.initialBps;
        return true;
    }
    PipelineReconfigureResult reconfigure(const EncodePipelineStart& next,
                                          std::string& err) override {
        if (ctrl_) {
            ++ctrl_->reconfigureCalls;
            if (ctrl_->reconfigureResult == PipelineReconfigureResult::RolledBack) {
                err = "injected rollback";
                return PipelineReconfigureResult::RolledBack;
            }
            if (ctrl_->reconfigureResult == PipelineReconfigureResult::UnsupportedOrFailed) {
                err = "injected fail";
                return PipelineReconfigureResult::UnsupportedOrFailed;
            }
        }
        lastBps = next.initialBps;
        return PipelineReconfigureResult::Applied;
    }
    void stop() noexcept override { running_ = false; }
    void setTargetBitrate(uint64_t bps) noexcept override { lastBps = bps; }
    void requestKeyframe() noexcept override {}
    bool running() const noexcept override { return running_; }

    std::shared_ptr<FakePipeControl> ctrl_;
    bool running_ = false;
    uint64_t lastBps = 0ULL;
};

class FakePictureHost final : public IPictureSupervisorHost {
  public:
    FakePictureHost()
        : pipeCtrl(std::make_shared<FakePipeControl>()), topology(picPort.events),
          vddPool(picPort.events),
          encodePoolObj(std::in_place, makeFactories(pipeCtrl), &orderWakeHub) {}

    static EncodePoolFactories makeFactories(const std::shared_ptr<FakePipeControl>& ctrl) {
        EncodePoolFactories f;
        f.makeCaptureHub = [] { return std::make_unique<FakeCaptureHub>(); };
        f.makeEncodePipeline = [ctrl] { return std::make_unique<FakeEncodePipeline>(ctrl); };
        f.probeAdapters = [] {
            EncodeAdapterCapacity cap{};
            cap.adapterIndex = 0U;
            cap.maxConcurrentSessions = 8U;
            cap.hardwareEncodeAvailable = true;
            return std::vector<EncodeAdapterCapacity>{cap};
        };
        return f;
    }

    bool takeRestoreDisplaysRequested() noexcept override {
        return std::exchange(restoreRequested, false);
    }
    bool isRestoreDisplaysRequested() const noexcept override { return restoreRequested; }
    void onPhysicalDisplaysRestored(bool physicalBlanked) override {
        lastRestoredBlanked = physicalBlanked;
        ++restoredCallbacks;
    }

    std::vector<PendingVirtualAcquire> takePendingVirtualAcquires() override {
        return std::exchange(pendingAcquires, {});
    }
    std::vector<uint64_t> takePendingVirtualLeaseReleases() override {
        return std::exchange(pendingReleases, {});
    }
    bool streamStillExists(uint32_t streamId) override { return liveStreams.contains(streamId); }
    bool commitVirtualDisplayAcquired(uint32_t, const std::string& sourceId,
                                      VirtualDisplayHandle handle,
                                      const VirtualDisplayHandleInfo&) override {
        acquiredHandles[sourceId] = handle;
        return true;
    }
    void onVirtualDisplayAcquireFailed(const std::string& sourceId, EndReason) override {
        failedAcquires.push_back(sourceId);
    }
    void onVirtualDisplayFirstFrames(const std::vector<std::string>& sourceIds) override {
        for (const auto& s : sourceIds) { firstFrames.push_back(s); }
    }

    PictureConvergenceSnapshot snapshotPictureConvergence() override { return snapshot; }
    bool hasAnyCastStream() override { return anyCastStream; }

    IPicturePort& picturePort() noexcept override { return picPort; }
    IPicturePort& poolWakePort() noexcept override { return picPort; }
    IDisplayTopologyPort& topologyPort() noexcept override { return topology; }
    IVirtualDisplayPool* virtualDisplayPool() noexcept override { return &vddPool; }
    IKeepAwakePort& keepAwakePort() noexcept override { return keepAwake; }
    ScreenWorkerEncodePool& encodePool() noexcept override { return encodePoolObj; }
    CursorLaneFanout& cursorFanout() noexcept override { return cursorFanoutObj; }
    ExternalPictureSink& externalPictureSink() noexcept override { return extPicSink; }
    PictureLink::Wake senderWake() noexcept override { return {}; }

    PictureLink* bindLanePicture(uint32_t streamId, bool isCast, IPicturePort& orderPort,
                                 const SendLimits& limits,
                                 ScreenLane** outCursorLane = nullptr) override {
        auto link =
            std::make_unique<PictureLink>(limits.maxFrameBytes, orderPort, PictureLink::Wake{});
        PictureLink* raw = link.get();
        links[streamId] = std::move(link);
        if (!isCast) {
            if (!lanes.contains(streamId)) {
                LaneSetup ls{};
                ls.streamId = streamId;
                ls.cipher = MediaCipher::ChaCha20Poly1305;
                lanes[streamId] = std::make_unique<ScreenLane>(ls);
            }
            if (outCursorLane != nullptr) { *outCursorLane = lanes[streamId].get(); }
        }
        return raw;
    }
    void clearLanePicture(uint32_t streamId, bool) override { links.erase(streamId); }
    ScreenLane* findNativeLane(uint32_t streamId) override {
        if (const auto it = lanes.find(streamId); it != lanes.end()) { return it->second.get(); }
        return nullptr;
    }

    bool tryActivateExternalPicture(uint64_t, bool, uint64_t, uint32_t, uint32_t) override {
        return true;
    }
    void onExternalPictureDetached() override {}

    void recordActiveDisplayStrategy(DisplayStrategy activeStrategy,
                                     std::optional<DisplayStrategyPreference>, bool) override {
        lastActiveStrategy = activeStrategy;
    }
    void onPictureFailed(PictureReason, const std::string&) override { ++pictureFailedCalls; }
    void onPictureWorking() override { ++pictureWorkingCalls; }
    void onStreamFailed(uint32_t streamId, EndReason, const std::string&) override {
        failedStreams.push_back(streamId);
    }
    void onCastPictureFailed(EndReason, const std::string&) override { ++castFailedCalls; }

    void runOnPort(const std::function<void()>& fn) override { fn(); }
    void log(LogLevel, const std::string&) const override {}

    std::shared_ptr<FakePipeControl> pipeCtrl;
    FakePicturePort picPort;
    FakeTopologyPort topology;
    FakeVddPool vddPool;
    FakeKeepAwake keepAwake;
    PipelineOrderWakeHub orderWakeHub;
    ScreenWorkerEncodePool encodePoolObj;
    CursorLaneFanout cursorFanoutObj;
    ExternalPictureSink extPicSink;
    PictureConvergenceSnapshot snapshot{};
    bool restoreRequested = false;
    bool lastRestoredBlanked = true;
    int restoredCallbacks = 0;
    bool anyCastStream = false;
    std::vector<PendingVirtualAcquire> pendingAcquires;
    std::vector<uint64_t> pendingReleases;
    std::map<uint32_t, bool> liveStreams;
    std::map<std::string, VirtualDisplayHandle> acquiredHandles;
    std::vector<std::string> failedAcquires;
    std::vector<std::string> firstFrames;
    std::map<uint32_t, std::unique_ptr<PictureLink>> links;
    std::map<uint32_t, std::unique_ptr<ScreenLane>> lanes;
    DisplayStrategy lastActiveStrategy = DisplayStrategy::Auto;
    int pictureFailedCalls = 0;
    int pictureWorkingCalls = 0;
    std::vector<uint32_t> failedStreams;
    int castFailedCalls = 0;
};

void testSatP02RestoreBeforeVirtualRelease() {
    FakePictureHost host;
    PicturePipelineSupervisor sup;
    host.restoreRequested = true;
    host.pendingReleases = {77ULL};
    sup.convergeVirtualReleases(host);

    CHECK(host.picPort.events.size() == 3U);
    CHECK(host.picPort.events[0] == "picture.restorePhysicalDisplays");
    CHECK(host.picPort.events[1] == "topology.restorePhysicalMonitors");
    CHECK(host.picPort.events[2] == "vdd.release:77");
    CHECK(!host.lastRestoredBlanked);
    CHECK(host.restoredCallbacks == 1);
}

void testRes7InPlaceReconfigureRollback() {
    FakePictureHost host;
    PicturePipelineSupervisor sup;
    host.snapshot.hasEncodePool = false;
    host.snapshot.pictureHealthy = true;

    WantedVideoRuntime w;
    w.streamId = 0xC0000001U;
    w.video.codec = VideoCodec::H264;
    w.video.width = 1920U;
    w.video.height = 1080U;
    w.video.fps = 60U;
    w.params.video = w.video;
    w.params.reportEveryFrames = 1U;
    w.effectiveDisplayStrategy = DisplayStrategy::PhysicalMirror;
    w.hdrMode = HdrMode::Sdr;
    host.snapshot.wantedMulti[w.streamId] = w;
    sup.convergePicture(host);
    CHECK(sup.singlePicture().stream == w.streamId);
    CHECK(host.picPort.startCalls == 1);

    // Attempt in-place reconfigure to 4K HDR -> fails -> RES-7 rolls back cleanly via start(prev)!
    host.picPort.allowReconfigure = false;
    VideoParams nextVideo{};
    nextVideo.codec = VideoCodec::Hevc;
    nextVideo.width = 3840U;
    nextVideo.height = 2160U;
    nextVideo.fps = 60U;
    nextVideo.hdr10 = true;
    host.snapshot.wantedMulti[w.streamId].video = nextVideo;
    host.snapshot.wantedMulti[w.streamId].hdrMode = HdrMode::Hdr10;
    sup.convergePicture(host);
    CHECK(host.picPort.reconfigureCalls == 1);
    CHECK(host.picPort.startCalls == 2);
    CHECK(host.failedStreams.empty());
    CHECK(sup.singlePicture().video.width == 1920U);
    CHECK(sup.singlePicture().hdrMode == HdrMode::Sdr);

    sup.detachPicture(host);
    CHECK(!sup.isActive());
}

void testMultiStreamPoolFanoutAndCursorRebindB10() {
    FakePictureHost host;
    PicturePipelineSupervisor sup(5ms);
    host.snapshot.hasEncodePool = true;
    host.snapshot.pictureHealthy = true;

    WantedVideoRuntime s1;
    s1.streamId = 0xC0000001U;
    s1.displaySourceId = "phys:1";
    s1.video.codec = VideoCodec::H264;
    s1.video.width = 1920U;
    s1.video.height = 1080U;
    s1.video.fps = 60U;
    s1.video.cursorChannel = true;
    s1.params.video = s1.video;
    s1.params.reportEveryFrames = 1U;

    WantedVideoRuntime s2;
    s2.streamId = 0xC0000002U;
    s2.displaySourceId = "phys:1";
    s2.video = s1.video;
    s2.params.video = s2.video;
    s2.params.reportEveryFrames = 1U;

    host.snapshot.wantedMulti[s1.streamId] = s1;
    host.snapshot.wantedMulti[s2.streamId] = s2;
    sup.convergePicture(host);
    CHECK(sup.multiPictures().size() == 2U);
    CHECK(host.cursorFanoutObj.currentTarget() == host.lanes[s2.streamId].get());

    // B-10: detaching stream 2 cleanly rebinds cursorFanout_ to surviving stream 1!
    sup.detachMultiStream(host, s2.streamId);
    CHECK(sup.multiPictures().size() == 1U);
    CHECK(host.cursorFanoutObj.currentTarget() == host.lanes[s1.streamId].get());

    // Keep-awake turns on while active, off after detach.
    sup.convergeKeepAwake(host);
    CHECK(host.keepAwake.held);
    sup.detachMultiPictures(host);
    sup.convergeKeepAwake(host);
    CHECK(!host.keepAwake.held);
    CHECK(host.cursorFanoutObj.currentTarget() == nullptr);
}

void testGameStreamAndAutoVirtualSatP02Fallback() {
    FakePictureHost host;
    PicturePipelineSupervisor sup(5ms);
    host.snapshot.hasEncodePool = true;
    host.snapshot.pictureHealthy = true;
    host.snapshot.configuredDisplayStrategy = DisplayStrategy::Auto;
    host.snapshot.virtualDriverId = VirtualDisplayDriverId::Satellite;
    host.topology.blanked = true;

    // 1. GameStream stream with VirtualCapture (resolved from Auto) acquires Auto VDD.
    WantedVideoRuntime gs;
    gs.streamId = GAMESTREAM_ATTACHMENT_ID;
    gs.isExternal = true;
    gs.displaySourceId = "primary";
    gs.displayKind = DisplaySourceKind::Physical;
    gs.effectiveDisplayStrategy = DisplayStrategy::VirtualCapture;
    gs.video = {VideoCodec::Hevc, 2560U, 1440U, 120U};
    gs.externalGen = 1ULL;
    host.snapshot.externalPictureGen = 1ULL;
    host.snapshot.wantedMulti[GAMESTREAM_ATTACHMENT_ID] = gs;

    sup.convergePicture(host);
    CHECK(sup.multiPictures().contains(GAMESTREAM_ATTACHMENT_ID));
    CHECK(sup.multiPictures().at(GAMESTREAM_ATTACHMENT_ID).isVirtual);
    CHECK(host.vddPool.infos.size() == 1U);

    // 2. Detaching last virtual stream obeys SAT-P0-2: restores physical monitors BEFORE
    // vdd.release!
    host.picPort.events.clear();
    host.snapshot.wantedMulti.clear();
    sup.convergePicture(host);
    CHECK(sup.multiPictures().empty());
    CHECK(host.vddPool.infos.empty());
    CHECK(host.picPort.events.size() == 2U);
    CHECK(host.picPort.events[0] == "topology.restorePhysicalMonitors");
    CHECK(host.picPort.events[1].rfind("vdd.release:", 0U) == 0U);

    // 3. Failed VDD acquire under Auto falls back cleanly to PhysicalMirror (Item 8).
    host.vddPool.allowAcquire = false;
    host.snapshot.wantedMulti[GAMESTREAM_ATTACHMENT_ID] = gs;
    sup.convergePicture(host);
    CHECK(sup.multiPictures().contains(GAMESTREAM_ATTACHMENT_ID));
    CHECK(!sup.multiPictures().at(GAMESTREAM_ATTACHMENT_ID).isVirtual);
    CHECK(host.lastActiveStrategy == DisplayStrategy::PhysicalMirror);
    sup.detachMultiPictures(host);
}

void testBlk02VirtualFramesResetAndBlk07ReconfigureGuards() {
    FakePictureHost host;
    PicturePipelineSupervisor sup(5ms);
    host.snapshot.hasEncodePool = true;
    host.snapshot.pictureHealthy = true;
    host.snapshot.configuredDisplayStrategy = DisplayStrategy::Auto;
    host.snapshot.virtualDriverId = VirtualDisplayDriverId::Satellite;
    host.topology.blanked = false;

    // 1. Non-Blocking #3: auto-virtual stream on "primary" gets distinct hubSourceId
    //    "auto-virtual:primary", while sibling physical stream on "primary" keeps "primary".
    WantedVideoRuntime vStream;
    vStream.streamId = 0xC0000011U;
    vStream.displaySourceId = "primary";
    vStream.displayKind = DisplaySourceKind::Physical;
    vStream.effectiveDisplayStrategy = DisplayStrategy::VirtualCapture;
    vStream.video = {VideoCodec::Hevc, 1920U, 1080U, 60U};
    vStream.params.video = vStream.video;
    vStream.params.reportEveryFrames = 1U;

    WantedVideoRuntime pStream;
    pStream.streamId = 0xC0000012U;
    pStream.displaySourceId = "primary";
    pStream.displayKind = DisplaySourceKind::Physical;
    pStream.effectiveDisplayStrategy = DisplayStrategy::PhysicalMirror;
    pStream.video = {VideoCodec::H264, 1920U, 1080U, 60U};
    pStream.params.video = pStream.video;
    pStream.params.reportEveryFrames = 1U;

    host.snapshot.wantedMulti[vStream.streamId] = vStream;
    host.snapshot.wantedMulti[pStream.streamId] = pStream;
    sup.convergePicture(host);
    CHECK(sup.multiPictures().at(vStream.streamId).hubSourceId == "auto-virtual:primary");
    CHECK(sup.multiPictures().at(pStream.streamId).hubSourceId == "primary");

    // 2. BLK-07 #1: updateMode() returning false forces detach + fresh VDD acquire!
    host.vddPool.allowUpdateMode = false;
    const int acquiresBefore = host.vddPool.acquireCalls;
    host.snapshot.wantedMulti[vStream.streamId].video = {VideoCodec::Hevc, 2560U, 1440U, 120U,
                                                         /*hdr10=*/true};
    host.snapshot.wantedMulti[vStream.streamId].hdrMode = HdrMode::Hdr10;
    sup.convergePicture(host);
    CHECK(host.vddPool.updateModeCalls == 1);
    CHECK(host.vddPool.acquireCalls == acquiresBefore + 1);
    CHECK(sup.multiPictures().at(vStream.streamId).video.width == 2560U);

    // 3. BLK-07 #2: RolledBack reconfigure must NOT retry every tick until mode changes!
    host.vddPool.allowUpdateMode = true;
    host.pipeCtrl->reconfigureResult = PipelineReconfigureResult::RolledBack;
    host.pipeCtrl->reconfigureCalls = 0;
    host.snapshot.wantedMulti[vStream.streamId].video = {VideoCodec::Hevc, 3840U, 2160U, 120U,
                                                         /*hdr10=*/true};
    for (int tick = 0; tick < 5; ++tick) { sup.convergePicture(host); }
    CHECK(host.pipeCtrl->reconfigureCalls == 1);
    CHECK(sup.multiPictures().at(vStream.streamId).video.width == 2560U);

    // Changing to a different mode clears the rejection and applies cleanly!
    host.pipeCtrl->reconfigureResult = PipelineReconfigureResult::Applied;
    host.snapshot.wantedMulti[vStream.streamId].video = {VideoCodec::H264, 1920U, 1080U, 120U,
                                                         /*hdr10=*/false};
    host.snapshot.wantedMulti[vStream.streamId].hdrMode = HdrMode::Sdr;
    sup.convergePicture(host);
    CHECK(host.pipeCtrl->reconfigureCalls == 2);
    CHECK(sup.multiPictures().at(vStream.streamId).video.width == 1920U);

    // 4. BLK-02: releasing the last virtual display resets virtualFramesDelivered to 0ULL!
    host.topology.setVirtualFramesDelivered(99ULL);
    CHECK(host.topology.lastVirtualFramesDelivered == 99ULL);
    sup.detachMultiStream(host, vStream.streamId);
    CHECK(host.topology.lastVirtualFramesDelivered == 0ULL);

    sup.detachMultiPictures(host);
}

} // namespace

int main() {
    try {
        testSatP02RestoreBeforeVirtualRelease();
        testRes7InPlaceReconfigureRollback();
        testMultiStreamPoolFanoutAndCursorRebindB10();
        testGameStreamAndAutoVirtualSatP02Fallback();
        testBlk02VirtualFramesResetAndBlk07ReconfigureGuards();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_picture_pipeline_supervisor: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
