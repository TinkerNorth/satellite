// SPDX-License-Identifier: LGPL-3.0-or-later

// What the trays say while a device shows the PC's screen or plays its sound: the rows of
// the menu and of the tooltip, the one item that stops it, and when a notification is due.
// They say as well what has become of Satellite's own files (core/file_notice.h).
// Pure: app/tray_screen.h reads the screen's service, and each tray draws in its own way.
#pragma once

#include "core/file_notice.h"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace satellite::tray {

// Where the picture or the sound is. The id tells two devices of one name apart.
struct ShownPlace {
    std::string id; // empty: nowhere
    std::string name;
};

struct ScreenSign {
    ShownPlace picture;
    ShownPlace sound; // only while it plays by itself: one that goes with the picture has no words
};

// The English words, which a language file replaces with its own.
struct ScreenWords {
    std::string allow = "Allow screen and sound";
    std::string screenOn = "Screen on %1$s";
    std::string soundOn = "Sound on %1$s";
    std::string stopScreen = "Stop showing the screen";
    std::string stopSound = "Stop playing the sound";
    std::string restoreDisplays = "Restore physical displays";
    std::string screenStarted = "%1$s is showing this PC's screen";
    std::string soundStarted = "%1$s is playing this PC's sound";
    std::string filesUnread = "Satellite cannot read its own files";
    // Of each trouble, in the order of FILE_TROUBLES; empty: as it is in English.
    std::array<std::string, FILE_TROUBLES.size()> troubles;
};

// Each under its key in web/lang, where the troubles are under "files." and their names.
inline constexpr std::array<std::pair<const char*, std::string ScreenWords::*>, 9> SCREEN_WORDS{{
    {"settings.screen.label", &ScreenWords::allow},
    {"tray.screen-on", &ScreenWords::screenOn},
    {"tray.sound-on", &ScreenWords::soundOn},
    {"tray.stop-screen", &ScreenWords::stopScreen},
    {"tray.stop-sound", &ScreenWords::stopSound},
    {"tray.restore-displays", &ScreenWords::restoreDisplays},
    {"tray.notify.screen", &ScreenWords::screenStarted},
    {"tray.notify.sound", &ScreenWords::soundStarted},
    {"tray.files-unread", &ScreenWords::filesUnread},
}};

enum class MenuCase : uint8_t {
    Sentence,
    Title, // a Mac's menus; no language but English has it
};

// The words of `locale`, whose file `strings` is. What the file does not have stays English.
ScreenWords screenWordsIn(const std::string& locale, const std::string& strings, MenuCase menus);

// The languages a system names, the first one first, as resolveCatalogLocale reads them:
// POSIX's "de_DE.UTF-8" is "de-DE", and its "C" is no language.
std::string languageList(const std::vector<std::string>& names);

ScreenSign signOf(ShownPlace picture, ShownPlace sound);

std::vector<std::string> signRows(const ScreenSign& sign, const ScreenWords& words);
// The same with long names cut, so that one name leaves room for the other.
std::vector<std::string> tooltipRows(const ScreenSign& sign, const ScreenWords& words);
// Empty: there is nothing to stop.
std::string stopItem(const ScreenSign& sign, const ScreenWords& words);
// Empty: no physical displays need restoring.
std::string restoreDisplaysItem(bool show, const ScreenWords& words);

// For a menu that takes `mark` for the sign of a mnemonic, as Windows takes "&" and GTK "_":
// one that stands in a name is doubled, which draws it once.
std::string menuLabel(const std::string& text, char mark);

enum class SignOf : uint8_t { Screen, Sound, Files };

struct ScreenNotice {
    SignOf of = SignOf::Screen;
    std::string text;
};

// The notifications due when `before` became `now`: a device began.
std::vector<ScreenNotice> noticesSince(const ScreenSign& before, const ScreenSign& now,
                                       const ScreenWords& words);

// The same for the files: what is new about them.
std::vector<ScreenNotice> noticesSince(const std::vector<FileNotice>& before,
                                       const std::vector<FileNotice>& now,
                                       const ScreenWords& words);
// For as long as one of them cannot be read.
std::vector<std::string> fileRows(const std::vector<FileNotice>& now, const ScreenWords& words);

} // namespace satellite::tray
