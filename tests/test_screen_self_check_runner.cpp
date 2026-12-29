// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic fast unit tests for ScreenSelfCheckRunner via narrow ISelfCheckHost.

#include "app/screen_self_check_runner.h"
#include "app/supervisor_host.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <thread>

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
    PictureStartResult start(const PictureStart&, IPictureSink& sink) override {
        ++startCalls;
        if (!allowStart) {
            return {false, PictureStage::Capture, PictureReason::GraphicsFailed, "boom", -11};
        }
        sink_ = &sink;
        return {true, PictureStage::Capture, PictureReason::None, {}, 0};
    }
    void orderChanged() noexcept override {
        if (sink_ == nullptr) { return; }
        if (const auto order = sink_->takeOrder(true)) {
            static constexpr uint8_t DUMMY_NAL[4] = {0, 0, 0, 1};
            EncodedPicture pic{};
            pic.annexB = DUMMY_NAL;
            pic.frame = order->frame;
            pic.refFrame = order->refFrame;
            pic.capturedAt = std::chrono::steady_clock::now();
            pic.encodeUs = 1200U;
            sink_->onPicture(pic);
        }
    }
    void stop() override {
        ++stopCalls;
        sink_ = nullptr;
    }
    void setChangeCallback(std::function<void()>) override {}

    bool allowStart = true;
    int startCalls = 0;
    int stopCalls = 0;

  private:
    IPictureSink* sink_ = nullptr;
};

class FakeSoundPort final : public ISoundPort {
  public:
    SoundSupport support() override { return {}; }
    SoundStartResult start(ISoundSink& sink) override {
        ++startCalls;
        if (!allowStart) { return {false, SoundReason::CaptureFailed, "no device", -5, 0}; }
        // Immediately deliver one 5 ms block so FirstSound completes with zero wait!
        static constexpr std::array<float, PC_SOUND_BLOCK_SAMPLES> silence{};
        sink.onSound(PcSoundBlock{silence}, std::chrono::steady_clock::now());
        return {true, SoundReason::None, {}, 0, 2U};
    }
    void stop() override { ++stopCalls; }
    void setChangeCallback(std::function<void()>) override {}

    bool allowStart = true;
    int startCalls = 0;
    int stopCalls = 0;
};

class FakeMediaSocket final : public IMediaSocket {
  public:
    bool open(uint16_t p, std::string& error) override {
        ++openCalls;
        if (!allowOpen) {
            error = "in use";
            return false;
        }
        boundPort = p;
        return true;
    }
    void close() override {
        ++closeCalls;
        boundPort = 0U;
    }
    uint16_t port() const noexcept override { return boundPort; }
    void stopReceiving() override {}
    ReceiveOutcome receive(std::span<uint8_t>, IncomingDatagram&) noexcept override {
        return ReceiveOutcome{};
    }
    SendOutcome send(std::span<const OutgoingDatagram>) noexcept override { return SendOutcome{}; }
    bool waitForRoom(std::chrono::microseconds) noexcept override { return true; }
    void setDestinations(std::span<const MediaAddress>) override {}
    void setSendBuffer(size_t) noexcept override {}
    size_t sendBufferBytes() const noexcept override { return size_t{1024} * size_t{1024}; }

    bool allowOpen = true;
    uint16_t boundPort = 0U;
    int openCalls = 0;
    int closeCalls = 0;
};

class FakeSelfCheckHost final : public ISelfCheckHost {
  public:
    FakeSelfCheckHost() : pool(std::in_place, EncodePoolFactories{}, &orderWakeHub) {
        sup.picture.reason = PictureReason::None;
        sup.picture.encoderName = "FakeHW";
        sup.picture.screen.width = 1920U;
        sup.picture.screen.height = 1080U;
        sup.picture.screen.refreshHz = 60U;
        sup.picture.screen.encoders[0] = HostEncoder{VideoCodec::H264, 3840U, 2160U, false, false};
        sup.picture.screen.encoderCount = 1U;
        sup.sound.reason = SoundReason::None;
    }

    void setCheckStep(CheckStep step) noexcept override { lastStep = step; }
    void setWaitingForConsent(bool waiting) noexcept override { waitingConsent = waiting; }
    SelfCheckHostSupport refreshHostSupport() override { return sup; }
    bool isStopping() const noexcept override { return false; }

    bool hasActivePicture() noexcept override { return activePic; }
    const AttachedPicture& activeSinglePicture() noexcept override { return singlePic; }
    const std::map<uint32_t, AttachedMultiPicture>& activeMultiPictures() noexcept override {
        return multiPics;
    }
    LivePictureProgress readLivePictureProgress(uint32_t, bool) override { return liveProgress; }

    bool hasActiveAudio() noexcept override { return activeAudio; }
    bool hasExternalAudioSubscriber() noexcept override { return externalAudioSub; }

    bool hasEncodePool() const noexcept override { return usePool; }
    ScreenWorkerEncodePool& encodePool() noexcept override { return pool; }
    IPicturePort& picturePort() noexcept override { return picPort; }
    IPicturePort& orderWakePort() noexcept override { return usePool ? poolWake : picPort; }
    IVirtualDisplayPool* virtualDisplayPool() noexcept override { return vddPoolPtr; }
    ISoundPort& soundPort() noexcept override { return sndPort; }
    AudioCaptureHub& audioHub() noexcept override { return hub; }
    ExternalPictureSink& externalPictureSink() noexcept override { return extPicSink; }
    ExternalSoundSink& externalSoundSink() noexcept override { return extSndSink; }
    IMediaSocket& mediaSocket() noexcept override { return socket; }
    satellite::TimedWake& workerWake() noexcept override { return wake; }

    bool isStoppedResponding() const noexcept override { return stoppedResponding; }
    bool isPortTaken() const noexcept override { return portTaken; }
    uint16_t configuredPort() const override { return 9879U; }
    size_t sendBufferBytes() const noexcept override { return socket.sendBufferBytes(); }
    bool ensureLanesRunningForCheck() override { return lanesRunning; }

    void onPictureFailed(PictureReason, const std::string&) override { ++pictureFailedCalls; }
    void onPictureWorking() override { ++pictureWorkingCalls; }
    void onSoundTemporarilyUnavailable(SoundReason, const std::string&) override {
        ++soundUnavailableCalls;
    }
    void onSoundRecovered() override { ++soundRecoveredCalls; }

    void runOnPort(const std::function<void()>& fn) override { fn(); }
    void log(LogLevel, const std::string&) const override {}

    SelfCheckHostSupport sup{};
    FakePicturePort picPort;
    FakePicturePort poolWake;
    FakeSoundPort sndPort;
    FakeMediaSocket socket;
    AudioCaptureHub hub;
    ExternalPictureSink extPicSink;
    ExternalSoundSink extSndSink;
    satellite::TimedWake wake;
    PipelineOrderWakeHub orderWakeHub;
    ScreenWorkerEncodePool pool;
    IVirtualDisplayPool* vddPoolPtr = nullptr;
    bool usePool = false;
    AttachedPicture singlePic{};
    std::map<uint32_t, AttachedMultiPicture> multiPics;
    LivePictureProgress liveProgress{};
    bool activePic = false;
    bool activeAudio = false;
    bool externalAudioSub = false;
    bool stoppedResponding = false;
    bool portTaken = false;
    bool lanesRunning = false;
    CheckStep lastStep = CheckStep::None;
    bool waitingConsent = false;
    int pictureFailedCalls = 0;
    int pictureWorkingCalls = 0;
    int soundUnavailableCalls = 0;
    int soundRecoveredCalls = 0;
};

void testIdleHappyPath() {
    FakeSelfCheckHost host;
    ScreenSelfCheckRunner runner(25ms, 15ms, 2ms);
    const ScreenCheck out = runner.runCheck(host);
    CHECK(out.ok());
    CHECK(out.frames > 0U);
    CHECK(out.heard);
    CHECK(out.codec == VideoCodec::H264);
    CHECK(out.meanEncodeUs.has_value() && *out.meanEncodeUs == 1200U);
    CHECK(host.picPort.startCalls == 1 && host.picPort.stopCalls == 1);
    CHECK(host.sndPort.startCalls == 1 && host.sndPort.stopCalls == 1);
    CHECK(host.socket.openCalls == 1 && host.socket.closeCalls == 1);
    CHECK(host.pictureWorkingCalls == 1);
    CHECK(host.soundRecoveredCalls == 1);
}

void testSatP04NeverStopsActiveAudioOrLivePicture() {
    FakeSelfCheckHost host;
    host.activePic = true;
    host.activeAudio = true;
    host.lanesRunning = true;
    PictureLink liveLink(STREAM_MAX_FRAME_BYTES, host.picPort, PictureLink::Wake{});
    host.singlePic.stream = 0xC0000001U;
    host.singlePic.link = &liveLink;
    host.singlePic.video.codec = VideoCodec::Hevc;
    host.singlePic.video.width = 1920U;
    host.singlePic.video.height = 1080U;
    host.singlePic.video.fps = 60U;
    host.liveProgress = {12U, 950U};

    ScreenSelfCheckRunner runner(25ms, 15ms, 2ms);
    const ScreenCheck out = runner.runCheck(host);
    CHECK(out.ok());
    CHECK(out.frames == 12U);
    CHECK(out.heard);
    // SAT-P0-4: zero calls to soundPort().start()/stop() AND zero picturePort().start()/stop()!
    CHECK(host.sndPort.startCalls == 0 && host.sndPort.stopCalls == 0);
    CHECK(host.picPort.startCalls == 0 && host.picPort.stopCalls == 0);
}

void testFaultReportingCaptureAndPort() {
    FakeSelfCheckHost host;
    host.picPort.allowStart = false;
    host.socket.allowOpen = false;
    ScreenSelfCheckRunner runner(10ms, 10ms, 2ms);
    const ScreenCheck out = runner.runCheck(host);
    CHECK(!out.ok());
    CHECK(out.failedStep == CheckStep::Capture);
    CHECK(host.pictureFailedCalls == 1);

    FakeSelfCheckHost host2;
    host2.socket.allowOpen = false;
    const ScreenCheck out2 = runner.runCheck(host2);
    CHECK(!out2.ok());
    CHECK(out2.failedStep == CheckStep::Send);
    CHECK(std::string_view(out2.reason) == PORT_IN_USE);
}

void testPoolSelfCheckWithHeadlessTempVddErrR404() {
    class TempVddPool final : public IVirtualDisplayPool {
      public:
        VirtualDisplayDriverInfo probeDriver() override { return {}; }
        uint32_t maxDisplays() const noexcept override { return 4U; }
        VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec&,
                                     VirtualDisplayHandleInfo& outInfo, std::string&) override {
            ++acquireCalls;
            outInfo.handle = 42ULL;
            outInfo.displayId = "disp:temp-vdd";
            return 42ULL;
        }
        bool updateMode(VirtualDisplayHandle, const VirtualDisplayAcquireSpec&,
                        VirtualDisplayHandleInfo&, std::string&) override {
            return true;
        }
        void release(VirtualDisplayHandle h) override {
            if (h == 42ULL) ++releaseCalls;
        }
        std::vector<VirtualDisplayHandleInfo> activeDisplays() const override { return {}; }
        std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle) const override {
            return std::nullopt;
        }
        int acquireCalls = 0;
        int releaseCalls = 0;
    };

    class SelfCheckHub final : public IDisplayCaptureHub {
      public:
        bool start(const DisplayCaptureHubStart& spec, std::string&) override {
            lastSpec = spec;
            started = true;
            return true;
        }
        void stop() noexcept override { started = false; }
        bool running() const noexcept override { return started; }
        uint64_t generation() const noexcept override { return 1ULL; }
        DisplayCaptureHubInfo info() const override { return {}; }
        void setCursorSink(ICursorSink*) noexcept override {}
        uint64_t latestFrameSequence() const noexcept override { return 1ULL; }
        void* nativeHubPointer() noexcept override { return this; }
        bool started = false;
        DisplayCaptureHubStart lastSpec{};
    };

    class SelfCheckPipe final : public IEncodePipeline {
      public:
        bool start(IDisplayCaptureHub&, const EncodePipelineStart&, IPictureSink& sink,
                   std::string&) override {
            sink_ = &sink;
            running_ = true;
            return true;
        }
        void stop() noexcept override {
            running_ = false;
            sink_ = nullptr;
        }
        void setTargetBitrate(uint64_t) noexcept override {}
        void requestKeyframe() noexcept override {}
        void orderChanged() noexcept override {
            if (sink_ == nullptr) return;
            if (const auto ord = sink_->takeOrder(true)) {
                static constexpr uint8_t NAL[4] = {0, 0, 0, 1};
                EncodedPicture pic{};
                pic.annexB = NAL;
                pic.frame = ord->frame;
                pic.refFrame = ord->refFrame;
                pic.capturedAt = std::chrono::steady_clock::now();
                pic.encodeUs = 800U;
                sink_->onPicture(pic);
            }
        }
        bool running() const noexcept override { return running_; }
        IPictureSink* sink_ = nullptr;
        bool running_ = false;
    };

    struct HubWakePort final : IPicturePort {
        explicit HubWakePort(PipelineOrderWakeHub& h) : hub(h) {}
        PictureSupport support() override { return {}; }
        PictureStartResult start(const PictureStart&, IPictureSink&) override { return {}; }
        void stop() override {}
        void setChangeCallback(std::function<void()>) override {}
        void orderChanged() noexcept override { hub.notifyAll(); }
        PipelineOrderWakeHub& hub;
    };

    TempVddPool vdd;
    FakeSelfCheckHost host;
    host.usePool = true;
    host.vddPoolPtr = &vdd;
    host.sup.picture.displays.clear(); // headless VDD-only host!
    host.sup.picture.virtualDisplayDriver.installed = true;
    host.sup.picture.virtualDisplayDriver.id = VirtualDisplayDriverId::Satellite;

    EncodePoolFactories f;
    SelfCheckHub* capturedHub = nullptr;
    f.makeCaptureHub = [&]() {
        auto h = std::make_unique<SelfCheckHub>();
        capturedHub = h.get();
        return h;
    };
    f.makeEncodePipeline = []() { return std::make_unique<SelfCheckPipe>(); };
    f.probeAdapters = []() {
        return std::vector<EncodeAdapterCapacity>{{0U, true, true, 8U, 0U, 0.0}};
    };
    host.pool.get().setFactories(std::move(f));

    struct PoolWakeSelfCheckHost final : ISelfCheckHost {
        PoolWakeSelfCheckHost(FakeSelfCheckHost& inner, HubWakePort& wp)
            : inner_(inner), wakePort_(wp) {}
        void setCheckStep(CheckStep s) noexcept override { inner_.setCheckStep(s); }
        void setWaitingForConsent(bool w) noexcept override { inner_.setWaitingForConsent(w); }
        SelfCheckHostSupport refreshHostSupport() override { return inner_.refreshHostSupport(); }
        bool isStopping() const noexcept override { return inner_.isStopping(); }
        bool hasActivePicture() noexcept override { return inner_.hasActivePicture(); }
        const AttachedPicture& activeSinglePicture() noexcept override {
            return inner_.activeSinglePicture();
        }
        const std::map<uint32_t, AttachedMultiPicture>& activeMultiPictures() noexcept override {
            return inner_.activeMultiPictures();
        }
        LivePictureProgress readLivePictureProgress(uint32_t id, bool c) override {
            return inner_.readLivePictureProgress(id, c);
        }
        bool hasActiveAudio() noexcept override { return inner_.hasActiveAudio(); }
        bool hasExternalAudioSubscriber() noexcept override {
            return inner_.hasExternalAudioSubscriber();
        }
        bool hasEncodePool() const noexcept override { return true; }
        ScreenWorkerEncodePool& encodePool() noexcept override { return inner_.encodePool(); }
        IPicturePort& picturePort() noexcept override { return inner_.picturePort(); }
        IPicturePort& orderWakePort() noexcept override { return wakePort_; }
        IVirtualDisplayPool* virtualDisplayPool() noexcept override {
            return inner_.virtualDisplayPool();
        }
        ISoundPort& soundPort() noexcept override { return inner_.soundPort(); }
        AudioCaptureHub& audioHub() noexcept override { return inner_.audioHub(); }
        ExternalPictureSink& externalPictureSink() noexcept override {
            return inner_.externalPictureSink();
        }
        ExternalSoundSink& externalSoundSink() noexcept override {
            return inner_.externalSoundSink();
        }
        IMediaSocket& mediaSocket() noexcept override { return inner_.mediaSocket(); }
        satellite::TimedWake& workerWake() noexcept override { return inner_.workerWake(); }
        bool isStoppedResponding() const noexcept override { return inner_.isStoppedResponding(); }
        bool isPortTaken() const noexcept override { return inner_.isPortTaken(); }
        uint16_t configuredPort() const override { return inner_.configuredPort(); }
        size_t sendBufferBytes() const noexcept override { return inner_.sendBufferBytes(); }
        bool ensureLanesRunningForCheck() override { return inner_.ensureLanesRunningForCheck(); }
        void onPictureFailed(PictureReason r, const std::string& d) override {
            inner_.onPictureFailed(r, d);
        }
        void onPictureWorking() override { inner_.onPictureWorking(); }
        void onSoundTemporarilyUnavailable(SoundReason r, const std::string& d) override {
            inner_.onSoundTemporarilyUnavailable(r, d);
        }
        void onSoundRecovered() override { inner_.onSoundRecovered(); }
        void runOnPort(const std::function<void()>& fn) override { inner_.runOnPort(fn); }
        void log(LogLevel l, const std::string& m) const override { inner_.log(l, m); }
        FakeSelfCheckHost& inner_;
        HubWakePort& wakePort_;
    };

    HubWakePort hubWake(host.orderWakeHub);
    PoolWakeSelfCheckHost wrapped(host, hubWake);
    ScreenSelfCheckRunner runner(25ms, 15ms, 2ms);
    const ScreenCheck out = runner.runCheck(wrapped);
    CHECK(out.ok());
    CHECK(out.frames > 0U);
    CHECK(out.meanEncodeUs.has_value() && *out.meanEncodeUs == 800U);
    CHECK(vdd.acquireCalls == 1 && vdd.releaseCalls == 1);
    CHECK(host.picPort.startCalls == 0);
    CHECK(capturedHub != nullptr);
}

} // namespace

int main() {
    try {
        testIdleHappyPath();
        testSatP04NeverStopsActiveAudioOrLivePicture();
        testFaultReportingCaptureAndPort();
        testPoolSelfCheckWithHeadlessTempVddErrR404();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_screen_self_check_runner: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
