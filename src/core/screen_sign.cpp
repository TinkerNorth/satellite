// SPDX-License-Identifier: LGPL-3.0-or-later
#include "screen_sign.h"

#include "json.h"
#include "tray_status.h"

#include <algorithm>
#include <string_view>

namespace satellite::tray {

namespace {

constexpr std::string_view NAME_HERE = "%1$s";
constexpr const char* ELLIPSIS = "\xE2\x80\xA6";
// In UTF-16 units. Two of these and both rows' words fit in a tooltip, in every language.
constexpr size_t LONGEST_NAME = 32;

// The name goes in as it is: it is a person's, and no format.
std::string withName(const std::string& words, const std::string& name) {
    std::string out = words;
    const size_t at = out.find(NAME_HERE);
    if (at != std::string::npos) out.replace(at, NAME_HERE.size(), name);
    return out;
}

// As the dashboard shows it. A TV's name comes from the network, and where its bytes are no
// UTF-8, which neither a Mac's menu nor D-Bus takes, JSON's writer puts U+FFFD.
std::string readable(const std::string& name) {
    Json text;
    return jsonParse(jsonDump(name), text) ? text.get<std::string>() : std::string();
}

std::string shortened(const std::string& name) {
    if (endOfUnits(name, LONGEST_NAME) == name.size()) return name;
    return name.substr(0, endOfUnits(name, LONGEST_NAME - 1)) + ELLIPSIS;
}

bool begins(const ShownPlace& before, const ShownPlace& now) {
    return !now.id.empty() && now.id != before.id;
}

} // namespace

ScreenWords screenWordsIn(const std::string& locale, const std::string& strings, MenuCase menus) {
    ScreenWords words;
    if (menus == MenuCase::Title) {
        words.allow = "Allow Screen and Sound";
        words.stopScreen = "Stop Showing the Screen";
        words.stopSound = "Stop Playing the Sound";
        words.restoreDisplays = "Restore Physical Displays";
    }
    Json file;
    if (locale == "en" || !jsonParse(strings, file) || !file.is_object()) return words;
    for (const auto& [key, word] : SCREEN_WORDS) words.*word = jsonStr(file, key, words.*word);
    for (size_t i = 0; i < FILE_TROUBLES.size(); ++i) {
        words.troubles[i] = jsonStr(file, (std::string("files.") + FILE_TROUBLES[i].name).c_str());
    }
    return words;
}

std::string languageList(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& name : names) {
        std::string tag = name.substr(0, name.find_first_of(".@"));
        std::replace(tag.begin(), tag.end(), '_', '-');
        if (tag.empty() || tag == "C" || tag == "POSIX") continue;
        if (!out.empty()) out += ',';
        out += tag;
    }
    return out;
}

ScreenSign signOf(ShownPlace picture, ShownPlace sound) {
    if (sound.id == picture.id) sound = {};
    picture.name = readable(picture.name);
    sound.name = readable(sound.name);
    return {std::move(picture), std::move(sound)};
}

std::vector<std::string> signRows(const ScreenSign& sign, const ScreenWords& words) {
    std::vector<std::string> out;
    if (!sign.picture.id.empty()) out.push_back(withName(words.screenOn, sign.picture.name));
    if (!sign.sound.id.empty()) out.push_back(withName(words.soundOn, sign.sound.name));
    return out;
}

std::vector<std::string> tooltipRows(const ScreenSign& sign, const ScreenWords& words) {
    ScreenSign cut = sign;
    cut.picture.name = shortened(sign.picture.name);
    cut.sound.name = shortened(sign.sound.name);
    return signRows(cut, words);
}

std::string stopItem(const ScreenSign& sign, const ScreenWords& words) {
    if (!sign.picture.id.empty()) return words.stopScreen;
    return sign.sound.id.empty() ? std::string() : words.stopSound;
}

std::string restoreDisplaysItem(bool show, const ScreenWords& words) {
    return show ? words.restoreDisplays : std::string();
}

std::string menuLabel(const std::string& text, char mark) {
    std::string out;
    for (const char c : text) {
        if (c == mark) out += c;
        out += c;
    }
    return out;
}

std::vector<ScreenNotice> noticesSince(const ScreenSign& before, const ScreenSign& now,
                                       const ScreenWords& words) {
    std::vector<ScreenNotice> out;
    if (begins(before.picture, now.picture)) {
        out.push_back({SignOf::Screen, withName(words.screenStarted, now.picture.name)});
    }
    if (begins(before.sound, now.sound)) {
        out.push_back({SignOf::Sound, withName(words.soundStarted, now.sound.name)});
    }
    return out;
}

std::vector<ScreenNotice> noticesSince(const std::vector<FileNotice>& before,
                                       const std::vector<FileNotice>& now,
                                       const ScreenWords& words) {
    std::vector<ScreenNotice> out;
    for (const FileNotice& notice : now) {
        if (std::find(before.begin(), before.end(), notice) != before.end()) continue;
        const std::string& text = words.troubles[static_cast<size_t>(notice.trouble)];
        out.push_back({SignOf::Files, text.empty() ? rowOf(notice.trouble).english : text});
    }
    return out;
}

std::vector<std::string> fileRows(const std::vector<FileNotice>& now, const ScreenWords& words) {
    const bool isUnread = std::any_of(now.begin(), now.end(), [](const FileNotice& notice) {
        return rowOf(notice.trouble).lasts;
    });
    return isUnread ? std::vector<std::string>{words.filesUnread} : std::vector<std::string>{};
}

} // namespace satellite::tray
