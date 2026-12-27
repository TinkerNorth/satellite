// SPDX-License-Identifier: LGPL-3.0-or-later
// Linux runtime screen/sound/apps/keep-awake/sign tests. Exercises the real
// dlopen-backed Linux ports safely in headless environments (zero crashes, zero
// unsolicited portal popups) and verifies live OpenH264 encoding, no-reordering
// SPS headers, and Again tiny-frame discipline when libopenh264 is available.
#include "core/screen/stream_headers.h"
#include "platform/linux/screen/dbus_runtime.h"
#include "platform/linux/screen/dl_loader.h"
#include "platform/linux/screen/linux_apps.h"
#include "platform/linux/screen/linux_keep_awake.h"
#include "platform/linux/screen/linux_picture_port.h"
#include "platform/linux/screen/linux_pixel_convert.h"
#include "platform/linux/screen/linux_screen_sign.h"
#include "platform/linux/screen/linux_sound.h"
#include "platform/linux/screen/nvenc_linux_encoder.h"
#include "platform/linux/screen/openh264_linux_encoder.h"
#include "platform/linux/screen/vaapi_encoder.h"
#include "platform/linux/screen/vulkan_video_encoder.h"
#include "test_util.h"

#include <nvenc/nvEncodeAPI.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::linuxos;

namespace {

void testDynamicLibraryGraceful() {
    TEST("DynamicLibrary returns false cleanly for nonexistent shared libraries and symbols");
    DynamicLibrary lib;
    EXPECT(!lib.isOpen());
    constexpr std::array<const char*, 2> MISSING = {"libnonexistent_satellite_probe_1.so.99",
                                                    "libnonexistent_satellite_probe_2.so"};
    EXPECT(!lib.openFirst(MISSING));
    EXPECT(!lib.isOpen());
    using DummyFn = int (*)();
    DummyFn fn = nullptr;
    EXPECT(!lib.load("nonexistent_symbol", fn));
    EXPECT(fn == nullptr);
}

void testDbusSenderSanitizer() {
    TEST("sanitizeDbusSenderName converts unique bus names to portal handle segments");
    EXPECT_EQ(sanitizeDbusSenderName(":1.42"), std::string("1_42"));
    EXPECT_EQ(sanitizeDbusSenderName(":1.102.3"), std::string("1_102_3"));
    EXPECT_EQ(sanitizeDbusSenderName("plain.name"), std::string("plain_name"));
    EXPECT_EQ(sanitizeDbusSenderName(""), std::string());
}

void testActiveSignExtraction() {
    TEST("activeSignFromOverview extracts screen, cast, and distinct-sound device names");
    ScreenOverview empty;
    const ActiveScreenSign idle = activeSignFromOverview(empty);
    EXPECT(idle.screenDevice.empty() && idle.soundDevice.empty());

    ScreenOverview watching;
    ScreenOverview::Viewer v1;
    v1.name = "Living Room TV";
    v1.params.video = VideoParams{VideoCodec::H264, 1920, 1080, 60};
    v1.params.audioChannels = 2;
    watching.viewers.push_back(v1);
    const ActiveScreenSign sameDevice = activeSignFromOverview(watching);
    EXPECT_EQ(sameDevice.screenDevice, std::string("Living Room TV"));
    EXPECT(sameDevice.soundDevice.empty());

    ScreenOverview::Viewer v2;
    v2.name = "Emir's Phone";
    v2.params.audioChannels = 2;
    watching.viewers.push_back(v2);
    const ActiveScreenSign split = activeSignFromOverview(watching);
    EXPECT_EQ(split.screenDevice, std::string("Living Room TV"));
    EXPECT_EQ(split.soundDevice, std::string("Emir's Phone"));

    ScreenOverview soundOnly;
    ScreenOverview::Viewer v3;
    v3.name = "";
    v3.params.audioChannels = 2;
    soundOnly.viewers.push_back(v3);
    const ActiveScreenSign fallback = activeSignFromOverview(soundOnly);
    EXPECT(fallback.screenDevice.empty());
    EXPECT_EQ(fallback.soundDevice, std::string("a paired device"));
}

void testHeadlessProbingIsSafe() {
    TEST("Linux ports probe gracefully without display, D-Bus, PipeWire, or GPU");
    // Individual encoder probes must never crash or throw when drivers are absent.
    const NvencProbeInfo nv = probeNvencLinux();
    const std::vector<LinuxRenderNodeProbe> va = probeVaapiNodes("");
    const VulkanVideoProbeInfo vk = probeVulkanVideoLinux();
    const bool hasSw = probeOpenH264Linux();
    EXPECT(nv.maxWidth > 0 && vk.maxWidth > 0);
    EXPECT(va.size() <= 8U);

    // Picture port support() must never return NotOnThisSystem on Linux and must
    // never spawn interactive dialogs.
    LinuxPicturePort picture([] { return std::string(); }, [](const std::string&) {});
    const PictureSupport ps = picture.support();
    EXPECT(ps.reason != PictureReason::NotOnThisSystem);
    if (!hasSw && !nv.available && va.empty()) {
        EXPECT(ps.reason == PictureReason::NoEncoder || ps.reason == PictureReason::NoDisplay ||
               ps.reason == PictureReason::NotPermitted ||
               ps.reason == PictureReason::GraphicsFailed);
    }
    picture.stop();
    EXPECT(picture.restorePhysicalDisplays());

    // Sound port probes cleanly without crashing when no daemon is running.
    LinuxSoundPort sound;
    const SoundSupport ss = sound.support();
    EXPECT(ss.reason != SoundReason::NotOnThisSystem);
    EXPECT_EQ(ss.periodMs, 5.0);
    sound.stop();

    // Apps port lists cleanly and handles unknown app IDs safely.
    LinuxAppsPort apps;
    const std::vector<FoundApp> found = apps.list();
    EXPECT(found.size() <= 1U);
    EXPECT(apps.start("unknown-app").has_value());
    EXPECT(apps.askToClose("desktop", true) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose("systemd", true) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose("kwin_wayland", true) == AppCloseAttempt::Refused);

    // Keep-awake hold/release is safe without a session/system bus.
    LinuxKeepAwakePort keepAwake;
    keepAwake.hold(true);
    keepAwake.hold(false);

    // LinuxScreenSign starts, syncs, and stops cleanly with zero crashes without D-Bus.
    LinuxScreenSign sign([] {}, [] { return 9877; }, "dish-satellite-symbolic");
    sign.start();
    sign.sync({"Living Room TV", ""});
    sign.sync({"", ""});
    sign.stop();
}

void testOpenH264LiveEncodeIfPresent() {
    TEST("OpenH264 live encode produces zero-reorder H.264 and tiny Again frames when installed");
    if (!probeOpenH264Linux()) return;

    OpenH264LinuxEncoder enc;
    PictureStart what;
    what.video = {VideoCodec::H264, 320, 180, 60};
    what.bitsPerSecond = 2'000'000;
    what.maxFrameBytes = 1'000'000;
    const PictureStartResult started = enc.start(what, 320, 180);
    EXPECT_TELLING(started.started, started.detail << " code=" << started.code);
    if (!started.started) return;

    // Synthesize a BGRx test pattern (320x180).
    constexpr uint32_t W = 320;
    constexpr uint32_t H = 180;
    std::vector<uint8_t> bgrx(size_t{W} * H * 4U, 0);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            const size_t off = (size_t{y} * W + x) * 4U;
            bgrx[off + 0] = static_cast<uint8_t>((x * 255U) / W);
            bgrx[off + 1] = static_cast<uint8_t>((y * 255U) / H);
            bgrx[off + 2] = static_cast<uint8_t>(((x + y) * 127U) / (W + H));
            bgrx[off + 3] = 255U;
        }
    }

    CapturedFrame frame;
    frame.width = W;
    frame.height = H;
    frame.stride = W * 4U;
    frame.drmFormat = FOURCC_XRGB8888;
    frame.data = bgrx.data();
    frame.dataSize = bgrx.size();
    frame.capturedAt = std::chrono::steady_clock::now();

    PictureOrder order;
    order.kind = PictureOrderKind::Keyframe;
    order.frame = 1;
    order.bitsPerSecond = 2'000'000;
    order.targetBytes = 40'000;
    order.maxBytes = 1'000'000;

    const LinuxEncodeResult keyRes = enc.encode({frame, order, true, false});
    EXPECT(keyRes.status == LinuxEncodeStatus::Ok);
    EXPECT(!keyRes.annexB.empty());
    EXPECT(whatReordering(VideoCodec::H264, keyRes.annexB) == Reordering::SaysNone);

    // Dynamic bitrate reconfigure.
    EXPECT(enc.reconfigureBitrate(4'000'000));

    // Repeated `Again` orders on the static frame must stay tiny (<= 4 * 1200 bytes).
    constexpr size_t SMALL = size_t{4} * 1200;
    for (uint32_t f = 2; f <= 10; f++) {
        order.kind = PictureOrderKind::Again;
        order.frame = f;
        order.refFrame = f - 1;
        order.bitsPerSecond = 4'000'000;
        const LinuxEncodeResult againRes = enc.encode({frame, order, false, true});
        EXPECT(againRes.status == LinuxEncodeStatus::Ok);
        EXPECT_TELLING(!againRes.annexB.empty() && againRes.annexB.size() <= SMALL,
                       "Again frame " << f << " was " << againRes.annexB.size() << " bytes");
    }

    enc.stop();
}

void testNvencAndVaapiAbiContracts() {
    TEST("NVENC official header ABI versions, struct sizes, FORCEIDR, and VA-API misc offsets & "
         "frame_num wrapping");
    // NVENC official ABI invariants (guards against truncated structs or missing version bit 31).
    EXPECT((NV_ENC_CONFIG_VER & (1U << 31U)) != 0U);
    EXPECT((NV_ENC_PRESET_CONFIG_VER & (1U << 31U)) != 0U);
    EXPECT((NV_ENC_INITIALIZE_PARAMS_VER & (1U << 31U)) != 0U);
    EXPECT((NV_ENC_PIC_PARAMS_VER & (1U << 31U)) != 0U);
    EXPECT((NV_ENC_RECONFIGURE_PARAMS_VER & (1U << 31U)) != 0U);
    EXPECT_EQ(static_cast<uint32_t>(NV_ENC_PIC_FLAG_FORCEIDR), 0x2U);
    EXPECT(sizeof(NV_ENC_CONFIG) >= 3584U);
    EXPECT(sizeof(NV_ENC_PRESET_CONFIG) >= 5128U);
    EXPECT(sizeof(NV_ENC_LOCK_BITSTREAM) >= 1544U);
    EXPECT(sizeof(NV_ENC_PIC_PARAMS) >= 3344U);

    // VA-API misc parameter payload must begin at byte offset 4 (never shifted to +8).
    EXPECT_EQ(offsetof(VaMiscRateControlLayout, bitsPerSecond), size_t{4});
    EXPECT_EQ(offsetof(VaMiscHrdLayout, initialBufferFullness), size_t{4});
    EXPECT_EQ(offsetof(VaMiscFrameRateLayout, framerate), size_t{4});

    // VA-API H.264 frame_num wraps modulo 16 across frame 16+ matching log2_max_frame_num_minus4=0.
    EXPECT_EQ(vaapiWrapH264FrameNum(0U), uint16_t{0});
    EXPECT_EQ(vaapiWrapH264FrameNum(15U), uint16_t{15});
    EXPECT_EQ(vaapiWrapH264FrameNum(16U), uint16_t{0});
    EXPECT_EQ(vaapiWrapH264FrameNum(17U), uint16_t{1});
    EXPECT_EQ(vaapiWrapH264FrameNum(31U), uint16_t{15});
    EXPECT_EQ(vaapiWrapH264FrameNum(32U), uint16_t{0});

    // Single-reference contract across Linux encoders until real LTR/multi-ref exists.
    NvencLinuxEncoder nvEnc;
    VaapiEncoder vaEnc("/dev/dri/renderD128");
    OpenH264LinuxEncoder swEnc;
    EXPECT_EQ(nvEnc.maxReferenceDistance(), 1U);
    EXPECT_EQ(vaEnc.maxReferenceDistance(), 1U);
    EXPECT_EQ(swEnc.maxReferenceDistance(), 1U);
}

void testVerifiedProcessSignalEscalation() {
    TEST("sendVerifiedSignalToProcess refuses PID 1, self PID, denylist, and wrong startTime, "
         "and force-kills a SIGTERM-trapping subprocess");
    const int selfPid = static_cast<int>(::getpid());
    EXPECT(!sendVerifiedSignalToProcess(1, 0U, "systemd", SIGTERM));
    EXPECT(!sendVerifiedSignalToProcess(selfPid, 0U, "test_linux_screen_runtime", SIGKILL));
    EXPECT(!sendVerifiedSignalToProcess(selfPid, 0U, "gnome-shell", SIGKILL));

    const pid_t child = ::fork();
    EXPECT(child >= 0);
    if (child == 0) {
        if (::signal(SIGTERM, SIG_IGN) == SIG_ERR) ::_exit(126);
        for (int i = 0; i < 600; ++i) ::pause();
        ::_exit(0);
    }
    if (child <= 0) return;

    // Wait briefly for child to install SIG_IGN and read its real /proc/<pid>/stat.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::ifstream statFile("/proc/" + std::to_string(child) + "/stat");
    std::string statLine;
    EXPECT(static_cast<bool>(std::getline(statFile, statLine)));
    const std::optional<uint64_t> startTicks = parseProcStatStartTime(statLine);
    EXPECT(startTicks.has_value());

    std::ifstream commFile("/proc/" + std::to_string(child) + "/comm");
    std::string comm;
    EXPECT(static_cast<bool>(std::getline(commFile, comm)));

    if (startTicks) {
        // Mismatched startTime (PID reuse protection) must refuse to signal.
        EXPECT(!sendVerifiedSignalToProcess(static_cast<int>(child), *startTicks + 1ULL, comm,
                                            SIGKILL));
        // SIGTERM is delivered cleanly, and the child ignores it.
        EXPECT(sendVerifiedSignalToProcess(static_cast<int>(child), *startTicks, comm, SIGTERM));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        int status = 0;
        EXPECT_EQ(::waitpid(child, &status, WNOHANG), 0);
        // Verified SIGKILL terminates the stubborn child cleanly.
        EXPECT(sendVerifiedSignalToProcess(static_cast<int>(child), *startTicks, comm, SIGKILL));
        EXPECT_EQ(::waitpid(child, &status, 0), child);
    } else {
        if (::kill(child, SIGKILL) == 0) {
            int status = 0;
            EXPECT_EQ(::waitpid(child, &status, 0), child);
        }
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_screen_runtime", [] {
        testDynamicLibraryGraceful();
        testDbusSenderSanitizer();
        testActiveSignExtraction();
        testNvencAndVaapiAbiContracts();
        testHeadlessProbingIsSafe();
        testOpenH264LiveEncodeIfPresent();
        testVerifiedProcessSignalEscalation();
    });
}
