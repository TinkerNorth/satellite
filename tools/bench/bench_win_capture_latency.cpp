// SPDX-License-Identifier: LGPL-3.0-or-later
// Opt-in Windows GPU capture-to-encode latency A/B benchmark (M4 Gate Section 5.2).
// Compares legacy WindowsPicturePort vs unified WinDisplayCaptureHub + WinEncodePipeline
// on identical local GPU hardware.
// Measures BOTH:
//   1. Fresh-frame E2E capture->convert->encode latency (t_onPicture - pic.capturedAt,
//      strictly on fresh DXGI frames where pic.capturedAt advances!).
//   2. Steady-state GPU encode time (pic.encodeUs) across all encoded frames.
// Pass criterion: p50 delta <= +0.30 ms AND p99 delta <= +0.50 ms.

#ifdef _WIN32

#include "core/screen/picture_port.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_display_probe.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#ifndef SATELLITE_BENCH_UNIFIED_ONLY
#include "platform/windows/screen/windows_picture_port.h"
#endif

#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::win;

namespace {

struct Scoped1msTimer {
    Scoped1msTimer() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~Scoped1msTimer() {
        if (active) timeEndPeriod(1);
    }
    bool active = false;
};

struct BenchStats {
    size_t freshSamples = 0U;
    double freshP50Ms = 0.0;
    double freshP95Ms = 0.0;
    double freshP99Ms = 0.0;
    size_t encSamples = 0U;
    double encP50Ms = 0.0;
    double encP95Ms = 0.0;
    double encP99Ms = 0.0;
};

double percentile(const std::vector<double>& sorted, double p) noexcept {
    if (sorted.empty()) return 0.0;
    const size_t idx = std::min<size_t>(
        sorted.size() - 1U, static_cast<size_t>(p * static_cast<double>(sorted.size() - 1U)));
    return sorted[idx];
}

class BenchSink final : public IPictureSink {
  public:
    BenchSink(size_t warmup, size_t targetTotal, uint64_t bps, uint32_t fps)
        : warmup_(warmup), targetTotal_(targetTotal), bps_(bps), fps_(fps) {
        freshE2eMs_.reserve(targetTotal);
        encMs_.reserve(targetTotal);
        doneEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    }

    void setWakeFn(std::function<void()> fn) { wakeFn_ = std::move(fn); }

    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
        if (done_.load(std::memory_order_acquire)) return std::nullopt;
        const bool forced = forceAgain_.exchange(false, std::memory_order_acq_rel);
        if (!fresh && !forced) { return std::nullopt; }
        PictureOrder ord;
        const uint32_t f = ++frame_;
        ord.kind = (f == 1U) ? PictureOrderKind::Keyframe
                             : (fresh ? PictureOrderKind::Next : PictureOrderKind::Again);
        ord.frame = f;
        ord.refFrame = (f == 1U) ? 0U : (f - 1U);
        ord.bitsPerSecond = bps_;
        ord.targetBytes = static_cast<uint32_t>(bps_ / 8ULL / std::max<uint32_t>(fps_, 1U));
        ord.maxBytes = STREAM_MAX_FRAME_BYTES;
        return ord;
    }

    void onPicture(const EncodedPicture& pic) noexcept override {
        const auto now = std::chrono::steady_clock::now();
        const bool isNewCapture = (pic.capturedAt != lastCapturedAt_);
        lastCapturedAt_ = pic.capturedAt;

        const size_t n = ++received_;
        if (n > warmup_ && encMs_.size() < targetTotal_) {
            encMs_.push_back(static_cast<double>(pic.encodeUs) / 1000.0);
            if (isNewCapture) {
                const double e2e =
                    static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                            now - pic.capturedAt)
                                            .count()) /
                    1000.0;
                if (e2e >= 0.0 && e2e < 200.0) { freshE2eMs_.push_back(e2e); }
            }
            if (encMs_.size() >= targetTotal_) {
                done_.store(true, std::memory_order_release);
                if (doneEvent_) SetEvent(doneEvent_.get());
            }
        }
    }

    void onCannot() noexcept override {}
    void onLeftOut() noexcept override {}
    void onBlocked(bool) noexcept override {}
    void onFailed(PictureStage, int64_t code) noexcept override {
        failedCode_.store(code, std::memory_order_release);
        done_.store(true, std::memory_order_release);
        if (doneEvent_) SetEvent(doneEvent_.get());
    }

    bool waitDone(uint32_t fps, std::chrono::seconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        const auto interval = std::chrono::microseconds(1'000'000U / std::max<uint32_t>(fps, 1U));
        auto nextTick = std::chrono::steady_clock::now();
        while (!done_.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            forceAgain_.store(true, std::memory_order_release);
            if (wakeFn_) wakeFn_();
            nextTick += interval;
            const auto now = std::chrono::steady_clock::now();
            if (nextTick > now) {
                const auto waitMs = static_cast<DWORD>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(nextTick - now).count());
                if (waitMs > 0U && doneEvent_) {
                    WaitForSingleObject(doneEvent_.get(), waitMs);
                } else {
                    std::this_thread::yield();
                }
            }
        }
        return encMs_.size() >= targetTotal_;
    }

    BenchStats compute() const {
        BenchStats s;
        s.freshSamples = freshE2eMs_.size();
        s.encSamples = encMs_.size();
        if (!freshE2eMs_.empty()) {
            std::vector<double> sorted = freshE2eMs_;
            std::sort(sorted.begin(), sorted.end());
            s.freshP50Ms = percentile(sorted, 0.50);
            s.freshP95Ms = percentile(sorted, 0.95);
            s.freshP99Ms = percentile(sorted, 0.99);
        }
        if (!encMs_.empty()) {
            std::vector<double> sorted = encMs_;
            std::sort(sorted.begin(), sorted.end());
            s.encP50Ms = percentile(sorted, 0.50);
            s.encP95Ms = percentile(sorted, 0.95);
            s.encP99Ms = percentile(sorted, 0.99);
        }
        return s;
    }

    int64_t failedCode() const noexcept { return failedCode_.load(std::memory_order_acquire); }

  private:
    size_t warmup_;
    size_t targetTotal_;
    uint64_t bps_;
    uint32_t fps_;
    uint32_t frame_ = 0U;
    size_t received_ = 0U;
    std::chrono::steady_clock::time_point lastCapturedAt_{};
    std::vector<double> freshE2eMs_;
    std::vector<double> encMs_;
    std::atomic<bool> forceAgain_{false};
    std::atomic<bool> done_{false};
    std::atomic<int64_t> failedCode_{0};
    UniqueHandle doneEvent_;
    std::function<void()> wakeFn_;
};

void printStats(const char* label, const BenchStats& s) {
    std::cout << std::fixed << std::setprecision(3) << "  " << label << " | Encode (n="
              << s.encSamples << "): p50=" << s.encP50Ms << " ms, p95=" << s.encP95Ms
              << " ms, p99=" << s.encP99Ms << " ms | Fresh E2E (n=" << s.freshSamples
              << "): p50=" << s.freshP50Ms << " ms, p99=" << s.freshP99Ms << " ms\n";
}

bool runUnifiedBench(const VideoParams& video, uint64_t bps, size_t warmup, size_t frames,
                     BenchStats& out) {
    WinDisplayCaptureHub hub;
    DisplayCaptureHubStart hspec;
    hspec.sourceId = "primary";
    hspec.cursorChannel = true;
    std::string err;
    if (!hub.start(hspec, err)) {
        std::cerr << "Unified hub start failed: " << err << "\n";
        return false;
    }
    BenchSink sink(warmup, frames, bps, video.fps);
    WinEncodePipeline pipe;
    EncodePipelineStart pspec;
    pspec.video = video;
    pspec.video.cursorChannel = true;
    pspec.initialBps = bps;
    pspec.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
    pspec.hdrMode = video.hdr10 ? HdrMode::Auto : HdrMode::Sdr;
    sink.setWakeFn([&] { pipe.orderChanged(); });
    if (!pipe.start(hub, pspec, sink, err)) {
        std::cerr << "Unified pipeline start failed: " << err << "\n";
        hub.stop();
        return false;
    }
    const bool ok = sink.waitDone(video.fps, std::chrono::seconds(20));
    pipe.stop();
    hub.stop();
    out = sink.compute();
    return ok;
}

#ifndef SATELLITE_BENCH_UNIFIED_ONLY
bool runLegacyBench(const VideoParams& video, uint64_t bps, size_t warmup, size_t frames,
                    BenchStats& out) {
    WindowsPicturePort port;
    BenchSink sink(warmup, frames, bps, video.fps);
    PictureStart start;
    start.video = video;
    start.bitsPerSecond = bps;
    start.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
    start.displayStrategy = DisplayStrategy::PhysicalMirror;
    start.hdrMode = video.hdr10 ? HdrMode::Auto : HdrMode::Sdr;
    start.cursorChannel = true;
    sink.setWakeFn([&] { port.orderChanged(); });
    const PictureStartResult res = port.start(start, sink);
    if (!res.started) {
        std::cerr << "Legacy WindowsPicturePort start failed: " << res.detail << "\n";
        return false;
    }
    const bool ok = sink.waitDone(video.fps, std::chrono::seconds(20));
    port.stop();
    out = sink.compute();
    return ok;
}
#endif

} // namespace

int main(int argc, char** argv) {
    Scoped1msTimer timer1ms;
    size_t frames = 300U;
    size_t warmup = 40U;
    if (argc > 1) {
        const long parsed = std::strtol(argv[1], nullptr, 10);
        if (parsed >= 30L && parsed <= 5000L) frames = static_cast<size_t>(parsed);
    }

    std::atomic<bool> shadersVerified{false};
    const WinSystemProbeOutcome probe = probeWindowsSystem(nullptr, nullptr, shadersVerified);
    std::cout << "GPU Probe: adapter=" << probe.display.displayAdapter.name
              << " encoder=" << probe.choice.encoderName << " ("
              << probe.display.width << "x" << probe.display.height << "@"
              << probe.display.refreshHz << "Hz, hdr10=" << (probe.display.hdr10Supported ? 1 : 0)
              << ")\n";

    struct Profile {
        const char* name;
        VideoParams video;
        uint64_t bps;
    };
    const std::vector<Profile> profiles = {
        {"1080p120 40Mbps H264 SDR", VideoParams{VideoCodec::H264, 1920U, 1080U, 120U, false},
         40'000'000ULL},
        {"4K60 40Mbps HEVC", VideoParams{VideoCodec::Hevc, 3840U, 2160U, 60U,
                                         probe.display.hdr10Supported},
         40'000'000ULL},
    };

    bool allPass = true;
    for (const Profile& p : profiles) {
        std::cout << "\nProfile: " << p.name << "\n";
        // Pre-warm GPU P-state clock before A/B measurement so clock boost doesn't bias Run 1.
        {
            BenchStats discard{};
            (void)runUnifiedBench(p.video, p.bps, 10U, 60U, discard);
        }
        BenchStats unified{};
        const bool uOk = runUnifiedBench(p.video, p.bps, warmup, frames, unified);
        printStats("Unified (Hub+Pipe)", unified);
#ifndef SATELLITE_BENCH_UNIFIED_ONLY
        BenchStats legacy{};
        const bool lOk = runLegacyBench(p.video, p.bps, warmup, frames, legacy);
        printStats("Legacy (WinPicPort)", legacy);
        if (uOk && lOk) {
            const double encDp50 = unified.encP50Ms - legacy.encP50Ms;
            const double encDp99 = unified.encP99Ms - legacy.encP99Ms;
            std::cout << std::fixed << std::setprecision(3) << "  Encode Delta (Unified - Legacy): "
                      << "p50=" << (encDp50 >= 0.0 ? "+" : "") << encDp50
                      << " ms (gate <= +0.300 ms), p99=" << (encDp99 >= 0.0 ? "+" : "") << encDp99
                      << " ms (gate <= +0.500 ms)\n";
            if (unified.freshSamples >= 5U && legacy.freshSamples >= 5U) {
                const double freshDp50 = unified.freshP50Ms - legacy.freshP50Ms;
                const double freshDp99 = unified.freshP99Ms - legacy.freshP99Ms;
                std::cout << "  Fresh E2E Delta (Unified - Legacy): p50="
                          << (freshDp50 >= 0.0 ? "+" : "") << freshDp50
                          << " ms (gate <= +0.300 ms), p99=" << (freshDp99 >= 0.0 ? "+" : "")
                          << freshDp99 << " ms (gate <= +0.500 ms)\n";
                if (freshDp50 > 0.30 || freshDp99 > 0.50) { allPass = false; }
            }
            if (encDp50 > 0.30 || encDp99 > 0.50) { allPass = false; }
        } else {
            allPass = false;
        }
#else
        if (!uOk) allPass = false;
#endif
    }
    std::cout << "\nGate verdict: " << (allPass ? "PASS" : "FAIL") << "\n";
    return allPass ? 0 : 1;
}

#else
int main() { return 0; }
#endif
