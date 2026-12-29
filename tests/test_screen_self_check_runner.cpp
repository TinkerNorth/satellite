// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic fast unit tests for ScreenSelfCheckRunner via narrow ISelfCheckHost.

#include "app/screen_self_check_runner.h"
#include "app/supervisor_host.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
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
    size_t sendBufferBytes() const noexcept override { return 1024U * 1024U; }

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

    bool hasEncodePool() const noexcept override { return false; }
    ScreenWorkerEncodePool& encodePool() noexcept override { return pool; }
    IPicturePort& picturePort() noexcept override { return picPort; }
    IPicturePort& orderWakePort() noexcept override { return picPort; }
    IVirtualDisplayPool* virtualDisplayPool() noexcept override { return nullptr; }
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
    FakeSoundPort sndPort;
    FakeMediaSocket socket;
    AudioCaptureHub hub;
    ExternalPictureSink extPicSink;
    ExternalSoundSink extSndSink;
    satellite::TimedWake wake;
    PipelineOrderWakeHub orderWakeHub;
    ScreenWorkerEncodePool pool;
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
    CHECK(out2.reason == PORT_IN_USE);
}

} // namespace

int main() {
    testIdleHappyPath();
    testSatP04NeverStopsActiveAudioOrLivePicture();
    testFaultReportingCaptureAndPort();
    if (g_failures != 0) {
        std::cerr << g_failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "test_screen_self_check_runner: all checks passed\n";
    return EXIT_SUCCESS;
}
