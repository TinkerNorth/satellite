// SPDX-License-Identifier: LGPL-3.0-or-later

// ScreenWorker-owned self-check runner (capture, encode, sound, UDP port).
// Preserves SAT-P0-4: never stops or restarts ISoundPort while any stream is active.
#pragma once

#include "app/screen_check.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/picture_link.h"
#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"

#include <cstdint>
#include <optional>
#include <string>

namespace satellite::screen {

class ScreenService;

class ScreenSelfCheckRunner {
  public:
    ScreenSelfCheckRunner() = default;
    ScreenSelfCheckRunner(const ScreenSelfCheckRunner&) = delete;
    ScreenSelfCheckRunner& operator=(const ScreenSelfCheckRunner&) = delete;

    ScreenCheck runCheck(ScreenService& svc);

  private:
    struct PictureBreak {
        PictureStage stage = PictureStage::Capture;
        std::string words;
        int64_t code = 0;
    };

    static std::optional<PictureBreak> whatBroke(const PictureLink& link, uint32_t frames);
    void checkPicture(ScreenService& svc, const PictureSupport& support, ScreenCheck& out);
    uint32_t runPicture(ScreenService& svc, PictureLink& link, const VideoParams& video,
                        const SendLimits& limits, ScreenCheck& out);
    void checkLivePicture(ScreenService& svc, const PictureSupport& support, ScreenCheck& out);
    void failPictureCheck(ScreenService& svc, const PictureBreak& broke,
                          const PictureSupport& support, ScreenCheck& out);
    void checkSound(ScreenService& svc, const SoundSupport& support, ScreenCheck& out);
    void checkPort(ScreenService& svc, ScreenCheck& out);
};

} // namespace satellite::screen
