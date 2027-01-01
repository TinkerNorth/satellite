// SPDX-License-Identifier: LGPL-3.0-or-later
// The tray's sign that a device shows the PC's screen or plays its sound: its rows, its
// one item, when a notification is due, and its words in every language Satellite has.
#include "../src/core/catalog.h"
#include "../src/core/json.h"
#include "../src/core/screen_sign.h"
#include "../src/core/tray_status.h"
#include "test_util.h"

#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

using namespace satellite::tray;
using satellite::catalogLocales;
using satellite::Json;
using satellite::jsonParse;
using satellite::jsonStr;
using satellite::resolveCatalogLocale;

namespace {

ShownPlace nowhere() { return {}; }
ShownPlace tv() { return {"tv/Living room TV", "Living room TV"}; }
ShownPlace pixel() { return {"device/a", "Pixel 9"}; }
ShownPlace tablet() { return {"device/b", "Tablet"}; }

std::string languageFile(const std::string& locale) {
    std::ifstream in(std::string(WEB_LANG_DIR) + "/" + locale + ".json", std::ios::binary);
    EXPECT_TELLING(in.is_open(), locale);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Json stringsOf(const std::string& locale) {
    Json out;
    EXPECT_TELLING(jsonParse(languageFile(locale), out), locale);
    return out;
}

ScreenWords wordsIn(const std::string& locale, MenuCase menus = MenuCase::Sentence) {
    return screenWordsIn(locale, languageFile(locale), menus);
}

std::string joined(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& line : lines) {
        if (!out.empty()) out += " | ";
        out += line;
    }
    return out;
}

// What the menu shows under its status row, the item last.
std::string menu(const ScreenSign& sign, const ScreenWords& words = {}) {
    std::vector<std::string> lines = signRows(sign, words);
    lines.push_back("[" + stopItem(sign, words) + "]");
    return joined(lines);
}

std::string notices(const ScreenSign& before, const ScreenSign& now) {
    std::vector<std::string> said;
    for (const ScreenNotice& notice : noticesSince(before, now, {})) {
        said.push_back((notice.of == SignOf::Screen ? "screen: " : "sound: ") + notice.text);
    }
    return joined(said);
}

size_t timesIn(const std::string& text, std::string_view part) {
    size_t times = 0;
    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
        times++;
    }
    return times;
}

void testTheMenu() {
    TEST("nothing is on: no row, and nothing to stop");
    EXPECT_EQ(menu(signOf(nowhere(), nowhere())), std::string("[]"));

    TEST("the screen with its sound there: one row, and the item names the screen");
    const std::string tvAlone = "Screen on Living room TV | [Stop showing the screen]";
    EXPECT_EQ(menu(signOf(tv(), tv())), tvAlone);

    TEST("the screen in silence reads the same");
    EXPECT_EQ(menu(signOf(tv(), nowhere())), tvAlone);

    TEST("the sound alone: its row, and the item names the sound");
    EXPECT_EQ(menu(signOf(nowhere(), pixel())),
              std::string("Sound on Pixel 9 | [Stop playing the sound]"));

    TEST("both, in two places: a row each, and one item");
    EXPECT_EQ(menu(signOf(tv(), pixel())),
              std::string("Screen on Living room TV | Sound on Pixel 9 | "
                          "[Stop showing the screen]"));

    TEST("a name is shown as it is, whatever it looks like");
    EXPECT_EQ(menu(signOf({"device/c", "50% off %1$s"}, nowhere())),
              std::string("Screen on 50% off %1$s | [Stop showing the screen]"));

    TEST("a TV's name comes from the network: bytes that are no UTF-8 read as on the dashboard");
    EXPECT_EQ(menu(signOf({"tv/x", "Wohnzimmer \xE4 TV"}, nowhere())),
              std::string("Screen on Wohnzimmer \xEF\xBF\xBD TV | [Stop showing the screen]"));

    TEST("restoreDisplaysItem is present only when physical monitors need restoring");
    EXPECT_EQ(restoreDisplaysItem(false, {}), std::string());
    EXPECT_EQ(restoreDisplaysItem(true, {}), std::string("Restore physical displays"));
}

// "&" in a Windows menu and "_" in a GTK one mark the letter after them; two are one drawn.
void testMarksInNames() {
    const std::string row = "Sound on Tom & J\xC3\xBCrgen's SM_S911B_";

    TEST("a mark in a name is doubled for the menus that would swallow it, and nothing else is");
    EXPECT_EQ(menuLabel(row, '&'), std::string("Sound on Tom && J\xC3\xBCrgen's SM_S911B_"));
    EXPECT_EQ(menuLabel(row, '_'), std::string("Sound on Tom & J\xC3\xBCrgen's SM__S911B__"));
    EXPECT_EQ(menuLabel("a__b", '_'), std::string("a____b"));
    EXPECT_EQ(menuLabel("", '_'), std::string());
}

void testTheNotifications() {
    const ScreenSign nothing;
    const ScreenSign tvAlone = signOf(tv(), tv());
    const ScreenSign apart = signOf(tv(), pixel());
    const std::string tvShows = "screen: Living room TV is showing this PC's screen";
    const std::string pixelShows = "screen: Pixel 9 is showing this PC's screen";
    const std::string pixelPlays = "sound: Pixel 9 is playing this PC's sound";

    TEST("a device starts to show the screen: said once, and not again while it goes on");
    EXPECT_EQ(notices(nothing, tvAlone), tvShows);
    EXPECT_EQ(notices(tvAlone, tvAlone), std::string());

    TEST("a sound that comes with a picture has no notification of its own");
    EXPECT_EQ(notices(signOf(tv(), nowhere()), tvAlone), std::string());

    TEST("a device starts to play the sound by itself");
    EXPECT_EQ(notices(nothing, signOf(nowhere(), pixel())), pixelPlays);
    EXPECT_EQ(notices(tvAlone, apart), pixelPlays);

    TEST("both start, in two places: one each");
    EXPECT_EQ(notices(nothing, apart), tvShows + " | " + pixelPlays);

    TEST("another device takes the screen over");
    EXPECT_EQ(notices(tvAlone, signOf(pixel(), pixel())), pixelShows);

    TEST("another device of the same name is another device; one that is renamed is not");
    EXPECT_EQ(notices(signOf({"device/z", "Pixel 9"}, nowhere()), signOf(pixel(), nowhere())),
              pixelShows);
    EXPECT_EQ(notices(signOf({"device/a", "Phone"}, nowhere()), signOf(pixel(), nowhere())),
              std::string());

    TEST("what ends is not said");
    EXPECT_EQ(notices(apart, nothing), std::string());
    EXPECT_EQ(notices(apart, tvAlone), std::string());

    TEST("the picture leaves and the sound stays behind: from then on it plays by itself");
    EXPECT_EQ(notices(signOf(pixel(), pixel()), signOf(nowhere(), pixel())), pixelPlays);
    EXPECT_EQ(notices(signOf(pixel(), pixel()), signOf(tablet(), pixel())),
              "screen: Tablet is showing this PC's screen | " + pixelPlays);
}

void testTheFiles() {
    using satellite::FileNotice;
    using satellite::FileTrouble;
    const FileNotice unread{FileTrouble::SettingsUnsaved, "config.json"};
    const FileNotice happened{FileTrouble::SettingsFromCopy, "config.json.damaged-1"};
    const auto said = [](const std::vector<FileNotice>& before, const std::vector<FileNotice>& now,
                         const ScreenWords& words) {
        std::vector<std::string> out;
        for (const ScreenNotice& notice : noticesSince(before, now, words)) {
            EXPECT(notice.of == SignOf::Files);
            out.push_back(notice.text);
        }
        return joined(out);
    };

    TEST("what becomes of Satellite's own files is said once, in the person's language");
    EXPECT_EQ(said({}, {happened, unread}, {}),
              std::string(satellite::rowOf(happened.trouble).english) + " | " +
                  satellite::rowOf(unread.trouble).english);
    EXPECT_EQ(said({happened}, {happened, unread}, {}),
              std::string(satellite::rowOf(unread.trouble).english));
    EXPECT_EQ(said({happened, unread}, {happened}, {}), std::string());
    EXPECT_EQ(said({}, {unread}, wordsIn("de")),
              jsonStr(stringsOf("de"), "files.settings-unsaved"));

    TEST("the menu has a row for as long as a file cannot be read, and none for what has happened");
    EXPECT_EQ(joined(fileRows({}, {})), std::string());
    EXPECT_EQ(joined(fileRows({happened}, {})), std::string());
    EXPECT_EQ(joined(fileRows({happened, unread}, {})), ScreenWords{}.filesUnread);

    TEST("and the icon asks for attention as long");
    TrayStatusInput in;
    EXPECT(!trayNeedsAttention(in));
    in.isFileUnread = true;
    EXPECT(trayNeedsAttention(in));
}

void testEveryLanguageHasTheWords() {
    TEST("the English words are in the language file too, where a translator reads them");
    const Json file = stringsOf("en");
    const ScreenWords english;
    for (const auto& [key, word] : SCREEN_WORDS) {
        EXPECT_TELLING(jsonStr(file, key) == english.*word, key << ": " << jsonStr(file, key));
    }

    TEST("every other language has every word, its own, with a place for the name");
    for (const std::string& locale : catalogLocales()) {
        if (locale == "en") continue;
        const Json own = stringsOf(locale);
        const ScreenWords words = wordsIn(locale);
        for (const auto& [key, word] : SCREEN_WORDS) {
            const std::string& said = words.*word;
            EXPECT_TELLING(said == jsonStr(own, key) && said != english.*word,
                           locale << " " << key << ": " << said);
            EXPECT_TELLING(timesIn(said, "%1$s") == timesIn(english.*word, "%1$s"),
                           locale << " " << key << ": " << said);
        }
    }

    TEST("the switch is called in the tray what it is called on the page");
    for (const std::string& locale : catalogLocales()) {
        EXPECT_EQ(wordsIn(locale).allow, jsonStr(stringsOf(locale), "settings.screen.label"));
    }
}

void testTheMacsMenus() {
    TEST("a Mac's menu has title case in English, and its notification is a sentence still");
    const ScreenWords mac = wordsIn("en", MenuCase::Title);
    EXPECT_EQ(mac.allow, std::string("Allow Screen and Sound"));
    EXPECT_EQ(menu(signOf(tv(), tv()), mac),
              std::string("Screen on Living room TV | [Stop Showing the Screen]"));
    EXPECT_EQ(menu(signOf(nowhere(), pixel()), mac),
              std::string("Sound on Pixel 9 | [Stop Playing the Sound]"));
    EXPECT_EQ(restoreDisplaysItem(true, mac), std::string("Restore Physical Displays"));
    EXPECT_EQ(mac.screenStarted, ScreenWords{}.screenStarted);
    EXPECT_EQ(mac.soundStarted, ScreenWords{}.soundStarted);

    TEST("the other languages have no title case");
    for (const std::string& locale : catalogLocales()) {
        if (locale == "en") continue;
        const ScreenSign apart = signOf(tv(), pixel());
        EXPECT_EQ(menu(apart, wordsIn(locale, MenuCase::Title)), menu(apart, wordsIn(locale)));
        EXPECT_EQ(wordsIn(locale, MenuCase::Title).allow, wordsIn(locale).allow);
    }

    TEST("a language file that cannot be read leaves the English words, never a gap");
    const ScreenSign apart = signOf(tv(), pixel());
    for (const std::string broken : {"", "[1", "[]", "{\"tray.screen-on\": 5}"}) {
        EXPECT_EQ(menu(apart, screenWordsIn("de", broken, MenuCase::Sentence)), menu(apart));
        EXPECT_EQ(menu(apart, screenWordsIn("de", broken, MenuCase::Title)), menu(apart, mac));
    }
}

void testTheSystemsLanguage() {
    const auto chosen = [](const std::vector<std::string>& names) {
        return resolveCatalogLocale(languageList(names));
    };
    TEST("a POSIX name loses its encoding and its variant, and C names no language");
    EXPECT_EQ(languageList({"de_DE.UTF-8", "de_DE", "de.UTF-8", "de", "C"}),
              std::string("de-DE,de-DE,de,de"));
    EXPECT_EQ(languageList({"bs_BA@latin", "POSIX"}), std::string("bs-BA"));
    EXPECT_EQ(languageList({"C.UTF-8", "C"}), std::string());

    TEST("the first of the person's languages that Satellite has is the one the tray speaks");
    EXPECT_EQ(chosen({"de_DE.UTF-8", "de", "C"}), std::string("de"));
    EXPECT_EQ(chosen({"pt-BR", "en-US"}), std::string("pt-BR"));
    EXPECT_EQ(chosen({"nl-NL", "fr-CA", "en-CA"}), std::string("fr"));
    EXPECT_EQ(chosen({"en-GB", "de-DE"}), std::string("en"));
    EXPECT_EQ(chosen({"C"}), std::string("en"));
    EXPECT_EQ(chosen({}), std::string("en"));
}

// The tooltip of a tray that says all it has to say.
std::string tooltipOf(const ScreenSign& sign, const ScreenWords& words) {
    TrayStatusInput in;
    in.listening = true;
    in.activeControllers = 2;
    in.screenRows = tooltipRows(sign, words);
    return formatTrayTooltip(in);
}

void testTheTooltip() {
    TEST("the tooltip names the device first, then says what it always said");
    EXPECT_EQ(tooltipOf(signOf(tv(), pixel()), {}),
              std::string("Satellite \xC2\xB7 Screen on Living room TV \xC2\xB7 Sound on Pixel 9 "
                          "\xC2\xB7 2 / 16 \xC2\xB7 UDP :9876, Screen :9880, API :9443, "
                          "Web :9877"));

    TEST("a long name is cut there, between characters, and whole in the menu");
    const std::string emoji = "\xF0\x9F\x93\xBA"; // two UTF-16 units
    const std::string longest = std::string(29, 'n') + emoji + "x";
    const std::string tooLong = longest + "y";
    const ScreenSign fits = signOf({"device/l", longest}, nowhere());
    const ScreenSign cut = signOf({"device/l", tooLong}, nowhere());
    EXPECT_EQ(joined(tooltipRows(fits, {})), "Screen on " + longest);
    EXPECT_EQ(joined(tooltipRows(cut, {})),
              "Screen on " + std::string(29, 'n') + emoji + "\xE2\x80\xA6");
    EXPECT_EQ(joined(tooltipRows(signOf({"device/l", std::string(30, 'n') + emoji + "x"}, {}), {})),
              "Screen on " + std::string(30, 'n') + "\xE2\x80\xA6");
    EXPECT_EQ(joined(signRows(cut, {})), "Screen on " + tooLong);

    TEST("both places are named in every language, however long the names are");
    const ScreenSign apart =
        signOf({"device/l", std::string(500, 'n')}, {"device/m", std::string(500, 'm')});
    for (const std::string& locale : catalogLocales()) {
        const ScreenWords words = wordsIn(locale);
        const std::string tip = tooltipOf(apart, words);
        for (const std::string& row : tooltipRows(apart, words)) {
            EXPECT_TELLING(tip.find(row) != std::string::npos, locale << ": " << tip);
        }
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_screen_sign", [] {
        testTheMenu();
        testMarksInNames();
        testTheNotifications();
        testTheFiles();
        testEveryLanguageHasTheWords();
        testTheMacsMenus();
        testTheSystemsLanguage();
        testTheTooltip();
    });
}
