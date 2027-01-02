// SPDX-License-Identifier: LGPL-3.0-or-later

// What every tray needs of the screen's service: the sign that a device shows the screen or
// plays the sound, the one item that stops it, and the switch. And what has become of Satellite's
// own files. The Gui thread's alone.
#pragma once

#include "core/screen_sign.h"

#include <functional>
#include <string>
#include <vector>

namespace satellite::screen {
class ScreenService;
}

namespace satellite::tray {

class TrayScreen {
  public:
    using FileNotices = std::function<std::vector<FileNotice>()>;

    // The service outlives it.
    TrayScreen(screen::ScreenService& screen, ScreenWords words, FileNotices fileNotices);

    // Reads the service. What it returns is to be posted, and is returned once; all the
    // rest is as of the last call.
    std::vector<ScreenNotice> refresh();

    std::vector<std::string> rows() const;
    std::vector<std::string> tooltipRows() const;
    std::string restoreDisplaysItem() const; // empty: no physical displays to restore
    std::string stopItem() const;            // empty: there is nothing to stop
    bool physicalMonitorsBlanked() const { return physicalMonitorsBlanked_; }
    bool isFileUnread() const { return !fileRows(files_, words_).empty(); }
    size_t activeStreamCount() const { return activeStreamCount_; }
    bool castActive() const { return castActive_; }
    struct CastTargetItem {
        std::string targetId;
        std::string name;
        bool nativeDishOnline = false;
    };
    std::vector<CastTargetItem> castTargets() const { return castTargets_; }
    // Restores blanked physical monitors immediately without blocking Gui (P1-4).
    void restorePhysicalDisplays();
    // Starts casting directly to a discovered Cast TV target from the tray menu.
    void startCastToTarget(const std::string& targetId);
    // Cycles TV Telemetry HUD overlay (`off` -> `pinned` -> `off`).
    void toggleCastOverlay();
    // Ends the picture and the sound on every device, as Stop on the dashboard does.
    void stopEverything();

    // The switch works where the screen can be shown at all, and is off everywhere else.
    const std::string& switchLabel() const { return words_.allow; }
    bool switchWorks() const { return switchWorks_; }
    bool switchOn() const { return switchOn_; }

  private:
    screen::ScreenService& screen_;
    ScreenWords words_;
    FileNotices fileNotices_;
    std::vector<FileNotice> files_;
    ScreenSign sign_;
    bool switchWorks_ = false;
    bool switchOn_ = false;
    bool canRestoreDisplays_ = false;
    bool physicalMonitorsBlanked_ = false;
    size_t activeStreamCount_ = 0U;
    bool castActive_ = false;
    bool castOverlayPinned_ = false;
    std::vector<CastTargetItem> castTargets_;
};

// The words in the first of the person's `languages` that `webDir` has a file for.
ScreenWords loadScreenWords(const std::string& webDir, const std::vector<std::string>& languages,
                            MenuCase menus);

} // namespace satellite::tray
