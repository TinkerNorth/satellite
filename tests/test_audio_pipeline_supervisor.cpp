// SPDX-License-Identifier: LGPL-3.0-or-later
// Deterministic < 1 ms unit tests for AudioPipelineSupervisor via narrow IAudioSupervisorHost.

#include "app/audio_pipeline_supervisor.h"
#include "app/supervisor_host.h"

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

class FakeSoundPort final : public ISoundPort {
  public:
    SoundSupport support() override { return {}; }
    SoundStartResult start(ISoundSink&) override { return {}; }
    SoundStartResult start(const SoundStart& what, ISoundSink& sink) override {
        ++startCalls;
        lastStart = what;
        activeSink = &sink;
        if (!allowStart) { return {false, SoundReason::CaptureFailed, "forced start fail", -7, 0}; }
        const uint8_t ch =
            forcedCapturedChannels > 0U ? forcedCapturedChannels : what.requestedChannels;
        return {true, SoundReason::None, {}, 0, ch};
    }
    void stop() override {
        ++stopCalls;
        activeSink = nullptr;
    }
    void setChangeCallback(std::function<void()>) override {}

    int startCalls = 0;
    int stopCalls = 0;
    bool allowStart = true;
    uint8_t forcedCapturedChannels = 0U;
    SoundStart lastStart{};
    ISoundSink* activeSink = nullptr;
};

class FakeExternalSink final : public IExternalMediaSink {
  public:
    void onExternalVideoFrame(const EncodedPicture&) noexcept override {}
    void onExternalAudioPcm5ms(const float*, size_t sampleCount) noexcept override {
        lastSampleCount = sampleCount;
        ++audioPackets;
    }
    size_t lastSampleCount = 0U;
    int audioPackets = 0;
};

class FakeAudioHost final : public IAudioSupervisorHost {
  public:
    AudioConvergenceSnapshot snapshotAudioConvergence() override { return snapshot; }
    bool tryActivateExternalAudio(uint64_t externalGen, uint8_t channels) override {
        if (!externalValid || externalGen != validExternalGen) { return false; }
        extSoundSink.reset(&externalMediaSink, channels);
        externalActive = true;
        return true;
    }
    void onExternalAudioDetached() override {
        externalActive = false;
        ++externalDetachCount;
    }

    ISoundPort& soundPort() noexcept override { return port; }
    AudioCaptureHub& audioHub() noexcept override { return hub; }
    ExternalSoundSink& externalSoundSink() noexcept override { return extSoundSink; }
    PictureLink::Wake senderWake() noexcept override { return {}; }

    void updateAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                                 bool soundStrategyLocked) override {
        lastCapturedChannels = capturedChannels;
        lastRecovering = audioRecovering;
        lastStrategyLocked = soundStrategyLocked;
    }
    void onSoundFailed(SoundReason reason, int64_t code, const std::string& detail) override {
        ++soundFailedCalls;
        lastFailedReason = reason;
        lastFailedCode = code;
        lastFailedDetail = detail;
    }
    void onSoundTemporarilyUnavailable(SoundReason reason, const std::string& detail) override {
        ++soundUnavailableCalls;
        lastUnavailableReason = reason;
        lastUnavailableDetail = detail;
    }
    void runOnPort(const std::function<void()>& fn) override {
        ++onPortCalls;
        fn();
    }

    AudioConvergenceSnapshot snapshot{};
    FakeSoundPort port;
    AudioCaptureHub hub;
    FakeExternalSink externalMediaSink;
    ExternalSoundSink extSoundSink;
    bool externalValid = true;
    uint64_t validExternalGen = 1ULL;
    bool externalActive = false;
    int externalDetachCount = 0;
    uint8_t lastCapturedChannels = 0U;
    bool lastRecovering = false;
    bool lastStrategyLocked = false;
    int soundFailedCalls = 0;
    SoundReason lastFailedReason = SoundReason::None;
    int64_t lastFailedCode = 0;
    std::string lastFailedDetail;
    int soundUnavailableCalls = 0;
    SoundReason lastUnavailableReason = SoundReason::None;
    std::string lastUnavailableDetail;
    int onPortCalls = 0;
};

void testNoRestartOnDowngradeAud1Aud5() {
    FakeAudioHost host;
    AudioPipelineSupervisor sup;
    SoundRing ring1;
    SoundRing ring2;

    host.snapshot.soundHealthy = true;
    host.snapshot.configuredStrategy = SoundStrategy::Auto;
    host.snapshot.effectiveStrategy = SoundStrategy::Auto;
    host.snapshot.wanted[100U] = WantedAudioRuntime{
        8U, 5U,    false, false, 0U, AudioRouteMode::WithStream, AudioSourceKind::SystemDefault,
        0U, &ring1};
    sup.converge(host);
    CHECK(sup.portStarted());
    CHECK(host.port.startCalls == 1);
    CHECK(host.port.stopCalls == 0);
    CHECK(sup.capturedChannels() == 8U);
    CHECK(host.lastCapturedChannels == 8U);

    // Add 5.1 subscriber alongside 7.1 -> no port restart!
    host.snapshot.wanted[101U] = WantedAudioRuntime{
        6U, 5U,    false, false, 0U, AudioRouteMode::WithStream, AudioSourceKind::SystemDefault,
        0U, &ring2};
    sup.converge(host);
    CHECK(host.port.startCalls == 1);
    CHECK(host.port.stopCalls == 0);

    // Remove 7.1 viewer leaving only 5.1, then downgrade to 2.0 -> ZERO ISoundPort restarts!
    host.snapshot.wanted.erase(100U);
    sup.converge(host);
    CHECK(host.port.startCalls == 1);
    CHECK(host.port.stopCalls == 0);

    host.snapshot.wanted[101U].channels = 2U;
    sup.converge(host);
    CHECK(host.port.startCalls == 1);
    CHECK(host.port.stopCalls == 0);
    CHECK(sup.capturedChannels() == 8U);

    sup.detach(host);
    CHECK(!sup.portStarted());
    CHECK(host.port.stopCalls == 1);
}

void testRouteBothAndUpgradeRestart() {
    FakeAudioHost host;
    AudioPipelineSupervisor sup;
    SoundRing ring;

    host.snapshot.soundHealthy = true;
    host.snapshot.configuredStrategy = SoundStrategy::Auto;
    host.snapshot.effectiveStrategy = SoundStrategy::VirtualSink;
    host.snapshot.anyRouteBoth = true;
    host.snapshot.wanted[200U] = WantedAudioRuntime{
        2U, 5U, false, false, 0U, AudioRouteMode::Both, AudioSourceKind::SystemDefault, 0U, &ring};
    sup.converge(host);
    CHECK(host.port.startCalls == 1);
    CHECK(host.port.lastStart.strategy == SoundStrategy::LoopbackShared);
    CHECK(host.lastStrategyLocked);

    // Upgrade 2.0 -> 6 ch MUST restart capture port.
    host.snapshot.wanted[200U].channels = 6U;
    sup.converge(host);
    CHECK(host.port.startCalls == 2);
    CHECK(host.port.stopCalls == 1);
    CHECK(host.port.lastStart.requestedChannels == 6U);
    sup.detach(host);
}

void testExternalAudioAndWatchRecovery() {
    FakeAudioHost host;
    AudioPipelineSupervisor sup;

    host.snapshot.soundHealthy = true;
    host.validExternalGen = 42ULL;
    host.snapshot.wanted[GAMESTREAM_ATTACHMENT_ID] = WantedAudioRuntime{
        6U, 5U,     false, true, 42ULL, AudioRouteMode::WithStream, AudioSourceKind::SystemDefault,
        0U, nullptr};
    sup.converge(host);
    CHECK(sup.hasSubscriber(GAMESTREAM_ATTACHMENT_ID));
    CHECK(host.externalActive);

    // Deliver discrete 5.1 block lock-free via AudioCaptureHub -> ExternalSoundSink.
    std::vector<float> pcm(PC_SOUND_BLOCK_FRAMES * 6U, 0.25F);
    host.hub.onAudio(PcAudioBlock{pcm.data(), PC_SOUND_BLOCK_FRAMES, 6U},
                     std::chrono::steady_clock::now());
    CHECK(host.externalMediaSink.audioPackets == 1);
    CHECK(host.externalMediaSink.lastSampleCount == PC_SOUND_BLOCK_FRAMES * 6U);

    // Capture failure on external-only stream detaches external & marks sound unavailable.
    host.hub.onSoundFailed(-99);
    sup.watch(host);
    CHECK(!host.externalActive);
    CHECK(host.soundUnavailableCalls == 1);

    // Native subscriber capture failure -> watch() sets audioRecovering and calls onSoundFailed().
    SoundRing nativeRing;
    host.snapshot.wanted.clear();
    host.snapshot.wanted[300U] = WantedAudioRuntime{2U,
                                                    5U,
                                                    false,
                                                    false,
                                                    0U,
                                                    AudioRouteMode::WithStream,
                                                    AudioSourceKind::SystemDefault,
                                                    0U,
                                                    &nativeRing};
    sup.converge(host);
    host.hub.onSoundFailed(-99);
    sup.watch(host);
    CHECK(host.lastRecovering);
    CHECK(host.soundFailedCalls == 1);
    CHECK(host.lastFailedCode == -99);

    sup.detach(host);
    CHECK(host.externalDetachCount >= 1);
}

} // namespace

int main() {
    try {
        testNoRestartOnDowngradeAud1Aud5();
        testRouteBothAndUpgradeRestart();
        testExternalAudioAndWatchRecovery();
        if (g_failures != 0) {
            std::cerr << g_failures << " failure(s)\n";
            return EXIT_FAILURE;
        }
        std::cout << "test_audio_pipeline_supervisor: all checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return EXIT_FAILURE;
    }
}
