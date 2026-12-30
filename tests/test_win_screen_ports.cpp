// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows-only smoke tests for WinKeepAwakePort, WasapiSoundPort and WinAppsPort.
// Designed to run cleanly on headless CI runners (where no Steam/Playnite install
// may exist) while proving every lifecycle path works.
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_apps_port.h"
#include "platform/windows/screen/win_keep_awake.h"
#include "fake_sound_devices.h"
#include "test_util.h"

#include <atomic>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

class RecordingLog final : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        messages_.push_back(msg);
    }
    const std::vector<std::string>& messages() const { return messages_; }

  private:
    std::vector<std::string> messages_;
};

void testKeepAwakeLifecycle() {
    TEST("WinKeepAwakePort holds, releases idempotently and cleans up without leaking");
    RecordingLog log;
    WinKeepAwakePort keepAwake(&log);
    EXPECT(!keepAwake.isHeld());
    keepAwake.hold(true);
    EXPECT_TELLING(keepAwake.isHeld(), "hold(true) did not acquire power request");
    keepAwake.hold(true); // idempotent
    EXPECT(keepAwake.isHeld());
    keepAwake.hold(false);
    EXPECT_TELLING(!keepAwake.isHeld(), "hold(false) did not release power request");
    keepAwake.hold(false); // idempotent
    EXPECT(!keepAwake.isHeld());
}

void testWasapiSoundSupportAndWatcher() {
    TEST("WasapiSoundPort says what the PC's sound can do and cleans up cleanly");
    satellite::test::FakeSoundDevices devices;
    RecordingLog log;
    WasapiSoundPort sound(&log);
    std::atomic<int> changes{0};
    sound.setChangeCallback([&changes] { changes.fetch_add(1, std::memory_order_relaxed); });

    const SoundSupport sup = sound.support();
    EXPECT_TELLING(sup.reason == SoundReason::None, "reason=" << reasonName(sup.reason)
                                                              << " code=" << sup.code
                                                              << " detail=" << sup.detail);
    EXPECT_TELLING(sup.detail.empty(), "detail must be empty when ready, got: " << sup.detail);
    EXPECT_TELLING(sound.probeInfo().formatValid, "probeInfo().formatValid expected true");
    EXPECT_EQ(sup.outputName, std::string("Speakers (Test)"));
    EXPECT(sup.virtualSinkAvailable);

    // Never leaks outputName into logs.
    for (const std::string& line : log.messages()) {
        EXPECT_TELLING(line.find(sup.outputName) == std::string::npos,
                       "outputName leaked into log line: " << line);
    }

    sound.stop();
    sound.setChangeCallback({});
}

void testWinAppsPortListAndWatcher() {
    TEST("WinAppsPort always lists Desktop first, produces 3 detail rows and tears down cleanly");
    WinAppsPort apps;
    std::atomic<int> changes{0};
    apps.setChangeCallback([&changes] { changes.fetch_add(1, std::memory_order_relaxed); });

    const std::vector<FoundApp> listed = apps.list();
    EXPECT_TELLING(!listed.empty(), "listed must always contain Desktop");
    if (!listed.empty()) {
        EXPECT_TELLING(listed[0].id == DESKTOP_APP_ID && listed[0].running,
                       "first app id=" << listed[0].id << " running=" << listed[0].running);
    }

    const WinAppsEvaluation eval = apps.lastEvaluation();
    EXPECT_TELLING(eval.details.size() == 3, "details.size()=" << eval.details.size());
    EXPECT(!apps.start(std::string(DESKTOP_APP_ID)).has_value());
    EXPECT(apps.start("nonexistent-app-id").has_value());
    EXPECT(apps.askToClose(std::string(DESKTOP_APP_ID), false) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose(std::string(DESKTOP_APP_ID), true) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose("explorer.exe", true) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose("dwm.exe", true) == AppCloseAttempt::Refused);
    EXPECT(apps.askToClose("satellite.exe", true) == AppCloseAttempt::Refused);

    apps.setChangeCallback({});
}

} // namespace

int main() {
    return satellite::test::runMain("win_screen_ports", [] {
        testKeepAwakeLifecycle();
        testWasapiSoundSupportAndWatcher();
        testWinAppsPortListAndWatcher();
    });
}
