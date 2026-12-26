// SPDX-License-Identifier: LGPL-3.0-or-later
// Real macOS screen ports suite: KeepAwake, Apps (-dev gate + Calculator),
// CoreAudio support probe, Display preflight, and real VideoToolbox H.264/HEVC
// encoding (whatReordering, Amendment K, Amendment J, onLeftOut, SW fallback).
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "adapters/screen/mac_bitstream.h"
#include "app/screen_host.h"
#include "core/screen/stream_headers.h"
#include "picture_port_duties.h"
#include "platform/macos/screen/mac_apps_port.h"
#include "platform/macos/screen/mac_keep_awake_port.h"
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"
#include "test_util.h"

#import <CoreFoundation/CoreFoundation.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

// Captures full Annex B bytes, refFrame, and onLeftOut/onCannot/onFailed signals.
class RecordingPictureSink final : public IPictureSink {
  public:
    struct Answer {
        bool gotPicture = false;
        bool cannot = false;
        bool leftOut = false;
        bool failed = false;
        uint32_t frame = 0U;
        uint32_t refFrame = 0U;
        uint32_t encodeUs = 0U;
        std::chrono::steady_clock::time_point capturedAt{};
        std::vector<uint8_t> annexB;
    };

    std::optional<Answer> ask(IPicturePort& port, const PictureOrder& order) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            order_ = order;
            answer_.reset();
        }
        port.orderChanged();
        std::unique_lock<std::mutex> lock(mutex_);
        answered_.wait_for(lock, std::chrono::seconds(30), [this] { return answer_.has_value(); });
        return answer_;
    }

    void markStopped() noexcept { stopped_.store(true, std::memory_order_release); }
    uint32_t callsAfterStop() const noexcept {
        return callsAfterStop_.load(std::memory_order_acquire);
    }

    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
        if (stopped_.load(std::memory_order_acquire)) {
            callsAfterStop_.fetch_add(1U, std::memory_order_relaxed);
            return std::nullopt;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!order_ || (!fresh && !madeAtOnce(order_->kind))) return std::nullopt;
        return std::exchange(order_, std::nullopt);
    }

    void onPicture(const EncodedPicture& picture) noexcept override {
        if (stopped_.load(std::memory_order_acquire)) {
            callsAfterStop_.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        Answer out;
        out.gotPicture = true;
        out.frame = picture.frame;
        out.refFrame = picture.refFrame;
        out.encodeUs = picture.encodeUs;
        out.capturedAt = picture.capturedAt;
        try {
            out.annexB.assign(picture.annexB.begin(), picture.annexB.end());
        } catch (...) { out.failed = true; }
        deliver(std::move(out));
    }

    void onCannot() noexcept override {
        Answer out;
        out.cannot = true;
        deliver(std::move(out));
    }

    void onLeftOut() noexcept override {
        Answer out;
        out.leftOut = true;
        deliver(std::move(out));
    }

    void onBlocked(bool /*blocked*/) noexcept override {}

    void onFailed(PictureStage /*stage*/, int64_t /*code*/) noexcept override {
        Answer out;
        out.failed = true;
        deliver(std::move(out));
    }

  private:
    void deliver(Answer answer) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            answer_ = std::move(answer);
        }
        answered_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable answered_;
    std::optional<PictureOrder> order_;
    std::optional<Answer> answer_;
    std::atomic<bool> stopped_{false};
    std::atomic<uint32_t> callsAfterStop_{0U};
};

bool processHoldsDisplayAssertion(pid_t pid) {
    CFDictionaryRef assertions = nullptr;
    if (IOPMCopyAssertionsByProcess(&assertions) != kIOReturnSuccess || assertions == nullptr) {
        return false;
    }
    bool found = false;
    CFNumberRef const pidKey = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
    if (pidKey != nullptr) {
        const auto* const list = static_cast<CFArrayRef>(CFDictionaryGetValue(assertions, pidKey));
        if (list != nullptr) {
            const CFIndex count = CFArrayGetCount(list);
            for (CFIndex i = 0; i < count; ++i) {
                const auto* const item =
                    static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
                if (item == nullptr) continue;
                const auto* const type =
                    static_cast<CFStringRef>(CFDictionaryGetValue(item, kIOPMAssertionTypeKey));
                if (type != nullptr &&
                    CFStringCompare(type, kIOPMAssertionTypePreventUserIdleDisplaySleep, 0U) ==
                        kCFCompareEqualTo) {
                    found = true;
                    break;
                }
            }
        }
        CFRelease(pidKey);
    }
    CFRelease(assertions);
    return found;
}

void testPatternAndDevGating() {
    TEST("pattern source and dev apps require a -dev version");
    EXPECT(usesPatternScreen("2.5.0-dev", "pattern"));
    EXPECT(!usesPatternScreen("2.5.0-dev", "synthetic"));
    EXPECT(!usesPatternScreen("2.5.0", "pattern"));
    EXPECT(!usesPatternScreen("2.5.0-rc.1", "pattern"));

    const std::vector<std::string> releasePaths =
        parseDevAppPaths("2.5.0", "/System/Applications/Calculator.app");
    EXPECT(releasePaths.empty());

    const std::vector<std::string> devPaths =
        parseDevAppPaths("2.5.0-dev", " /System/Applications/Calculator.app :: /nonexistent.app ");
    EXPECT_EQ(devPaths.size(), size_t{2});
    EXPECT_EQ(devPaths[0], std::string("/System/Applications/Calculator.app"));
    EXPECT_EQ(devPaths[1], std::string("/nonexistent.app"));

    const std::string id = makeDevAppId("com.apple.calculator", "Calculator", 0U);
    EXPECT_EQ(id, std::string("dev:com.apple.calculator"));
    EXPECT(id.find('/') == std::string::npos);
}

void testKeepAwakePort() {
    TEST("MacKeepAwakePort acquires and releases IOKit display sleep assertion");
    const pid_t selfPid = getpid();
    {
        MacKeepAwakePort awake;
        EXPECT(!awake.isHeld());
        awake.hold(true);
        EXPECT(awake.isHeld());
        EXPECT(processHoldsDisplayAssertion(selfPid));
        awake.hold(true); // idempotent
        EXPECT(awake.isHeld());
        awake.hold(false);
        EXPECT(!awake.isHeld());
        awake.hold(true);
        EXPECT(awake.isHeld());
    }
    TEST("MacKeepAwakePort handles concurrent hold(true)/hold(false) calls cleanly");
    {
        MacKeepAwakePort awake;
        std::thread t1([&awake] {
            for (int i = 0; i < 16; ++i) {
                awake.hold(true);
                awake.hold(false);
            }
        });
        std::thread t2([&awake] {
            for (int i = 0; i < 16; ++i) {
                awake.hold(false);
                awake.hold(true);
            }
        });
        t1.join();
        t2.join();
        awake.hold(false);
        EXPECT(!awake.isHeld());
    }
    EXPECT(!processHoldsDisplayAssertion(selfPid));
}

void testMacAppsPort() {
    TEST("MacAppsPort lists existing dev apps in -dev builds and omits missing ones");
    MacAppsPort devPort("2.5.0-dev",
                        "/System/Applications/Calculator.app:/nonexistent/Missing.app");
    std::atomic<int> changes{0};
    devPort.setChangeCallback([&changes] { changes.fetch_add(1, std::memory_order_relaxed); });

    const std::vector<FoundApp> listed = devPort.list();
    bool sawCalculator = false;
    for (const FoundApp& app : listed) {
        EXPECT(app.id.find('/') == std::string::npos);
        if (app.kind == "dev") {
            EXPECT_EQ(app.name, std::string("Calculator"));
            sawCalculator = true;
        }
    }
    EXPECT(sawCalculator);
    EXPECT(devPort.start("dev:does-not-exist").has_value());

    TEST("MacAppsPort lists no dev apps in a release version");
    MacAppsPort releasePort("2.5.0", "/System/Applications/Calculator.app");
    for (const FoundApp& app : releasePort.list()) { EXPECT(app.kind != "dev"); }

    TEST("MacAppsPort refuses desktop and denylisted system bundles even with force=true");
    EXPECT(devPort.askToClose("desktop", true) == AppCloseAttempt::Refused);
    EXPECT(devPort.askToClose("com.apple.finder", true) == AppCloseAttempt::Refused);
    MacAppsPort finderPort("2.5.0-dev", "/System/Library/CoreServices/Finder.app");
    EXPECT(finderPort.askToClose("dev:com.apple.finder", true) == AppCloseAttempt::Refused);

    TEST("MacAppsPort force-terminates a stub .app that ignores SIGTERM (polite terminate)");
    const std::filesystem::path tempRoot =
        std::filesystem::temp_directory_path() /
        ("satellite-mac-close-test-" + std::to_string(static_cast<long>(::getpid())));
    const std::filesystem::path appBundle = tempRoot / "StubStubborn.app";
    const std::filesystem::path macOsDir = appBundle / "Contents" / "MacOS";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(macOsDir, ec);
    EXPECT(!ec);

    const std::filesystem::path plistPath = appBundle / "Contents" / "Info.plist";
    {
        std::ofstream plist(plistPath);
        plist << R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key>
  <string>com.tinkernorth.test.stubborn</string>
  <key>CFBundleName</key>
  <string>StubStubborn</string>
  <key>CFBundleExecutable</key>
  <string>StubStubborn</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>LSBackgroundOnly</key>
  <true/>
</dict>
</plist>
)";
    }
    const std::filesystem::path execPath = macOsDir / "StubStubborn";
    {
        std::ofstream script(execPath);
        script << "#!/bin/sh\ntrap '' TERM\nsleep 30\n";
    }
    EXPECT_EQ(::chmod(execPath.c_str(), 0755), 0);

    MacAppsPort stubPort("2.5.0-dev", appBundle.string());
    const std::string stubId = "dev:com.tinkernorth.test.stubborn";
    const auto isStubRunning = [&stubPort, &stubId] {
        for (const FoundApp& app : stubPort.list()) {
            if (app.id == stubId) return app.running;
        }
        return false;
    };
    const std::optional<int64_t> launchErr = stubPort.start(stubId);
    EXPECT_TELLING(!launchErr.has_value(),
                   "launch failed with code " << (launchErr ? *launchErr : 0));
    if (!launchErr.has_value()) {
        const auto waitRunning = [&](bool want, std::chrono::milliseconds limit) {
            const auto deadline = std::chrono::steady_clock::now() + limit;
            while (std::chrono::steady_clock::now() < deadline) {
                if (isStubRunning() == want) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return isStubRunning() == want;
        };
        EXPECT(waitRunning(true, std::chrono::milliseconds(3000)));
        // Polite close (`force=false`) sends terminate, which the stub traps and stays alive.
        const AppCloseAttempt polite = stubPort.askToClose(stubId, false);
        EXPECT(polite == AppCloseAttempt::Requested || polite == AppCloseAttempt::Refused);
        EXPECT(isStubRunning());
        // Escalated force close (`force=true`) MUST terminate it cleanly.
        const AppCloseAttempt forced = stubPort.askToClose(stubId, true);
        EXPECT(forced == AppCloseAttempt::AlreadyStopped || forced == AppCloseAttempt::Requested);
        EXPECT(waitRunning(false, std::chrono::milliseconds(2000)));
    }
    std::filesystem::remove_all(tempRoot, ec);
}

void testMacSoundPortSupport() {
    TEST("MacSoundPort::support reports available output or NoOutput without prompting");
    MacSoundPort sound;
    std::atomic<int> changes{0};
    sound.setChangeCallback([&changes] { changes.fetch_add(1, std::memory_order_relaxed); });
    const SoundSupport sup = sound.support();
    if (@available(macOS 14.2, *)) {
        EXPECT(sup.reason == SoundReason::None || sup.reason == SoundReason::NoOutput);
        if (sup.reason == SoundReason::None) EXPECT(!sup.outputName.empty());
    } else {
        EXPECT(sup.reason == SoundReason::NotOnThisSystem);
    }
}

void testDisplayPreflight() {
    TEST("MacPicturePort(Display) checks CGPreflightScreenCaptureAccess only and never prompts");
    MacPicturePort display(MacPictureSource::Display);
    display.setChangeCallback([] {});
    display.setChangeCallback(nullptr); // must unregister display reconfiguration callback
    display.setChangeCallback([] {});
    const PictureSupport sup = display.support();
    const bool permitted = preflightMacScreenCaptureAccess();
    if (!permitted) {
        EXPECT(sup.reason == PictureReason::NotPermitted || sup.reason == PictureReason::NoDisplay);
        EXPECT(faultOf(sup.reason) == MediaFault::BackendUnavailable);
        RecordingPictureSink sink;
        const PictureStartResult res =
            display.start({{VideoCodec::H264, 1280U, 720U, 60U}, 8'000'000ULL, 1'000'000U}, sink);
        EXPECT(!res.started);
        EXPECT(res.reason == PictureReason::NotPermitted);
    } else {
        EXPECT(sup.reason == PictureReason::None || sup.reason == PictureReason::NoDisplay);
    }
}

void runCodecChecks(VideoCodec codec, MacEncoderMode mode, const char* label) {
    TEST(std::string(label) + ": keyframe Annex B, whatReordering==SaysNone, Repair->onCannot");
    MacPicturePort port(MacPictureSource::Pattern, mode);
    const PictureSupport sup = port.support();
    EXPECT(sup.reason == PictureReason::None);

    const PictureStart startCfg{{codec, 1280U, 720U, 60U}, 12'000'000ULL, 2'000'000U};
    RecordingPictureSink sink;
    const PictureStartResult started = port.start(startCfg, sink);
    EXPECT_TELLING(started.started, started.detail << " code=" << started.code);
    if (!started.started) return;

    PictureOrder kf;
    kf.kind = PictureOrderKind::Keyframe;
    kf.frame = 1U;
    kf.refFrame = 0U;
    kf.targetBytes = 50'000U;
    kf.maxBytes = 2'000'000U;
    kf.bitsPerSecond = 12'000'000ULL;
    const auto kfAns = sink.ask(port, kf);
    EXPECT(kfAns && kfAns->gotPicture && !kfAns->annexB.empty());
    if (kfAns && kfAns->gotPicture) {
        const Reordering reord = whatReordering(codec, kfAns->annexB);
        EXPECT_TELLING(reord == Reordering::SaysNone, reorderingName(reord));
        EXPECT(isValidAnnexBAccessUnit(codec, kfAns->annexB, true));
    }

    PictureOrder repair;
    repair.kind = PictureOrderKind::Repair;
    repair.frame = 2U;
    repair.refFrame = 1U;
    repair.maxBytes = 2'000'000U;
    repair.bitsPerSecond = 12'000'000ULL;
    const auto repAns = sink.ask(port, repair);
    EXPECT(repAns && repAns->cannot);

    // Amendment J: 1/3 rate frames keep 1-frame budget (not 3x larger than 60 fps frames).
    TEST(std::string(label) + ": Amendment J (1/3 rate frame is no larger than full-rate frame)");
    uint64_t fullRateBytes = 0ULL;
    uint32_t fullRateCount = 0U;
    uint32_t frameNo = 2U;
    for (int i = 0; i < 12; ++i) {
        PictureOrder next;
        next.kind = PictureOrderKind::Next;
        next.frame = frameNo;
        next.refFrame = frameNo - 1U;
        next.targetBytes = 25'000U;
        next.maxBytes = 2'000'000U;
        next.bitsPerSecond = 12'000'000ULL;
        const auto ans = sink.ask(port, next);
        EXPECT(ans && ans->gotPicture && !ans->annexB.empty());
        if (ans && ans->gotPicture) {
            EXPECT(isValidAnnexBAccessUnit(codec, ans->annexB, false));
            fullRateBytes += ans->annexB.size();
            ++fullRateCount;
            ++frameNo;
        }
    }
    uint64_t thirdRateBytes = 0ULL;
    uint32_t thirdRateCount = 0U;
    for (int i = 0; i < 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // 1/3 of 60 fps
        PictureOrder next;
        next.kind = PictureOrderKind::Next;
        next.frame = frameNo;
        next.refFrame = frameNo - 1U;
        next.targetBytes = 25'000U;
        next.maxBytes = 2'000'000U;
        next.bitsPerSecond = 12'000'000ULL;
        const auto ans = sink.ask(port, next);
        EXPECT(ans && ans->gotPicture && !ans->annexB.empty());
        if (ans && ans->gotPicture) {
            thirdRateBytes += ans->annexB.size();
            ++thirdRateCount;
            ++frameNo;
        }
    }
    if (fullRateCount > 0U && thirdRateCount > 0U) {
        const uint64_t fullAvg = fullRateBytes / fullRateCount;
        const uint64_t thirdAvg = thirdRateBytes / thirdRateCount;
        std::cout << "  [" << label << "] Amendment J: full60 avg=" << fullAvg
                  << " B, 1/3-rate avg=" << thirdAvg << " B\n";
        // Must not blow up by 3x when paced at 1/3 rate; allow modest content variance.
        EXPECT_TELLING(thirdAvg <= (fullAvg * 14U) / 10U + 4096U,
                       "full=" << fullAvg << " B third=" << thirdAvg << " B");
    }

    // Dynamic bitrate change without restart + tight bitrate onLeftOut() check.
    TEST(std::string(label) + ": dynamic bitrate update and tight-rate onLeftOut without keyframe");
    uint32_t leftOutCount = 0U;
    uint32_t encodedAfterDrop = 0U;
    bool sawDrop = false;
    for (int i = 0; i < 20; ++i) {
        PictureOrder tight;
        tight.kind = PictureOrderKind::Next;
        tight.frame = frameNo;
        tight.refFrame = frameNo - 1U;
        tight.targetBytes = 208U;
        tight.maxBytes = 2'000'000U;
        tight.bitsPerSecond = 100'000ULL;
        const auto ans = sink.ask(port, tight);
        EXPECT(ans.has_value() && !ans->failed);
        if (!ans) break;
        if (ans->leftOut) {
            ++leftOutCount;
            sawDrop = true;
        } else if (ans->gotPicture) {
            EXPECT(isValidAnnexBAccessUnit(codec, ans->annexB, false));
            if (sawDrop) ++encodedAfterDrop;
            ++frameNo;
        }
    }
    for (int i = 0; i < 5; ++i) {
        PictureOrder recover;
        recover.kind = PictureOrderKind::Next;
        recover.frame = frameNo;
        recover.refFrame = frameNo - 1U;
        recover.targetBytes = 12'500U;
        recover.maxBytes = 2'000'000U;
        recover.bitsPerSecond = 6'000'000ULL;
        const auto ans = sink.ask(port, recover);
        EXPECT(ans.has_value() && !ans->failed);
        if (ans && ans->gotPicture) {
            EXPECT(isValidAnnexBAccessUnit(codec, ans->annexB, false));
            if (sawDrop) ++encodedAfterDrop;
            ++frameNo;
        }
    }
    std::cout << "  [" << label << "] Tight 100kbps: leftOut=" << leftOutCount
              << " encodedAfterDrop=" << encodedAfterDrop << "\n";
    if (mode == MacEncoderMode::HardwarePreferred) {
        // After any rate-control drop, encoder must continue predicting without crashing.
        EXPECT(leftOutCount == 0U || encodedAfterDrop > 0U);
    }

    port.stop();
    sink.markStopped();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(sink.callsAfterStop(), 0U);

    // Amendment K: expectTheLastPictureAgain from tests/picture_port_duties.h.
    TEST(std::string(label) + ": Amendment K (still picture repeats <= 4800 B)");
    MacPicturePort stillPort(MacPictureSource::Pattern, mode);
    stillPort.setStill(true);
    OneOrderSink dutySink;
    const PictureStartResult stillStart = stillPort.start(startCfg, dutySink);
    EXPECT(stillStart.started);
    if (stillStart.started) {
        expectTheLastPictureAgain(stillPort, dutySink);
        stillPort.stop();
    }
}

void testSustainedOneSecondRun(MacEncoderMode mode) {
    TEST("MacPicturePort(Pattern) encodes cleanly for 1 second and stops with zero stragglers");
    MacPicturePort port(MacPictureSource::Pattern, mode);
    const bool isSw = (mode == MacEncoderMode::SoftwareOnly);
    const uint32_t width = isSw ? 640U : 1920U;
    const uint32_t height = isSw ? 360U : 1080U;
    const uint32_t fps = isSw ? 30U : 60U;
    const uint64_t bps = isSw ? 4'000'000ULL : 18'000'000ULL;
    const PictureStart cfg{{VideoCodec::H264, width, height, fps}, bps, 2'000'000U};
    RecordingPictureSink sink;
    const PictureStartResult started = port.start(cfg, sink);
    EXPECT(started.started);
    if (!started.started) return;

    const auto now0 = std::chrono::steady_clock::now();
    const auto minRunUntil = now0 + std::chrono::seconds(1);
    const auto safetyCap = now0 + std::chrono::seconds(15);
    uint32_t frames = 0U;
    uint64_t totalEncodeUs = 0ULL;
    while (std::chrono::steady_clock::now() < safetyCap &&
           (std::chrono::steady_clock::now() < minRunUntil || frames < 5U)) {
        PictureOrder order;
        order.kind = (frames == 0U) ? PictureOrderKind::Keyframe : PictureOrderKind::Next;
        order.frame = frames + 1U;
        order.refFrame = (frames == 0U) ? 0U : frames;
        order.targetBytes = static_cast<uint32_t>(bps / 8ULL / fps);
        order.maxBytes = 2'000'000U;
        order.bitsPerSecond = bps;
        const auto ans = sink.ask(port, order);
        if (ans && ans->gotPicture) {
            EXPECT(isValidAnnexBAccessUnit(VideoCodec::H264, ans->annexB, frames == 0U));
            totalEncodeUs += ans->encodeUs;
            ++frames;
        }
    }
    port.stop();
    sink.markStopped();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_EQ(sink.callsAfterStop(), 0U);
    std::cout << "  1s " << width << "x" << height << "@" << fps
              << " VideoToolbox run: frames=" << frames
              << " meanEncodeUs=" << (frames > 0U ? totalEncodeUs / frames : 0ULL) << "\n";
    EXPECT_TELLING(frames >= 5U, "frames=" << frames);
}

void testVideoToolboxEncoders() {
    const MacEncoderProbe probe = probeMacVideoEncoders(MacEncoderMode::HardwarePreferred);
    std::cout << "  VideoToolbox probe: h264Hw=" << probe.hasH264Hardware
              << " hevcHw=" << probe.hasHevcHardware << " h264Sw=" << probe.hasH264Software
              << " hevcSw=" << probe.hasHevcSoftware << " name='" << probe.encoderName << "'\n";

    if (probe.hasH264Hardware) {
        runCodecChecks(VideoCodec::H264, MacEncoderMode::HardwarePreferred, "HW H.264");
        testSustainedOneSecondRun(MacEncoderMode::HardwarePreferred);
    } else {
        std::cout << "  NOTE: no hardware H.264 encoder present (VM/runner); exercising SW path\n";
        EXPECT(probe.hasH264Software);
        testSustainedOneSecondRun(MacEncoderMode::SoftwareOnly);
    }

    if (probe.hasHevcHardware) {
        runCodecChecks(VideoCodec::Hevc, MacEncoderMode::HardwarePreferred, "HW HEVC");
    } else if (probe.hasHevcSoftware) {
        std::cout << "  NOTE: no hardware HEVC encoder present (VM/runner); exercising SW path\n";
        runCodecChecks(VideoCodec::Hevc, MacEncoderMode::SoftwareOnly, "SW HEVC");
    }

    if (probe.hasH264Software) {
        TEST("SW H.264 fallback produces VideoToolbox (software) name and patched SaysNone SPS");
        MacPicturePort swPort(MacPictureSource::Pattern, MacEncoderMode::SoftwareOnly);
        const PictureSupport sup = swPort.support();
        EXPECT(sup.reason == PictureReason::None);
        EXPECT_EQ(sup.encoderName, std::string("VideoToolbox (software)"));

        RecordingPictureSink sink;
        const PictureStart cfg{{VideoCodec::H264, 640U, 360U, 30U}, 4'000'000ULL, 1'000'000U};
        const PictureStartResult started = swPort.start(cfg, sink);
        EXPECT(started.started);
        if (started.started) {
            PictureOrder kf;
            kf.kind = PictureOrderKind::Keyframe;
            kf.frame = 1U;
            kf.targetBytes = 20'000U;
            kf.maxBytes = 1'000'000U;
            kf.bitsPerSecond = 4'000'000ULL;
            const auto ans = sink.ask(swPort, kf);
            EXPECT(ans && ans->gotPicture && !ans->annexB.empty());
            if (ans && ans->gotPicture) {
                EXPECT(whatReordering(VideoCodec::H264, ans->annexB) == Reordering::SaysNone);
                EXPECT(isValidAnnexBAccessUnit(VideoCodec::H264, ans->annexB, true));
            }
            swPort.stop();
        }
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_screen_ports", [] {
        @autoreleasepool {
            testPatternAndDevGating();
            testKeepAwakePort();
            testMacAppsPort();
            testMacSoundPortSupport();
            testDisplayPreflight();
            testVideoToolboxEncoders();
        }
    });
}
