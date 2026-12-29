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

class ISelfCheckHost;

class ScreenSelfCheckRunner {
  public:
    ScreenSelfCheckRunner() = default;
    ScreenSelfCheckRunner(std::chrono::milliseconds pictureDuration,
                          std::chrono::milliseconds soundDuration,
                          std::chrono::milliseconds livePollInterval) noexcept
        : pictureDuration_(pictureDuration), soundDuration_(soundDuration),
          livePollInterval_(livePollInterval) {}
    ScreenSelfCheckRunner(const ScreenSelfCheckRunner&) = delete;
    ScreenSelfCheckRunner& operator=(const ScreenSelfCheckRunner&) = delete;

    ScreenCheck runCheck(ISelfCheckHost& host);

  private:
    struct PictureBreak {
        PictureStage stage = PictureStage::Capture;
        std::string words;
        int64_t code = 0;
    };

    static std::optional<PictureBreak> whatBroke(const PictureLink& link, uint32_t frames);
    void checkPicture(ISelfCheckHost& host, const PictureSupport& support, ScreenCheck& out);
    uint32_t runPicture(ISelfCheckHost& host, PictureLink& link, const VideoParams& video,
                        const SendLimits& limits, ScreenCheck& out);
    void checkLivePicture(ISelfCheckHost& host, const PictureSupport& support, ScreenCheck& out);
    void failPictureCheck(ISelfCheckHost& host, const PictureBreak& broke,
                          const PictureSupport& support, ScreenCheck& out);
    void checkSound(ISelfCheckHost& host, const SoundSupport& support, ScreenCheck& out);
    void checkPort(ISelfCheckHost& host, ScreenCheck& out);

    std::chrono::milliseconds pictureDuration_{1000};
    std::chrono::milliseconds soundDuration_{300};
    std::chrono::milliseconds livePollInterval_{20};
};

} // namespace satellite::screen
