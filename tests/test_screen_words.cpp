// SPDX-License-Identifier: LGPL-3.0-or-later
// What Satellite tells the PC's owner about its screen and its sound, held to the code:
// the switch is called the same wherever a person is sent to look for it, and every
// document that names Satellite's ports names the lane's.
#include "../src/core/json.h"
#include "../src/core/types.h"
#include "test_util.h"

#include <cctype>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

using satellite::Json;
using satellite::jsonParse;
using satellite::jsonStr;

namespace {

std::string fileOf(const std::string& path) {
    std::ifstream in(std::string(REPO_DIR) + "/" + path, std::ios::binary);
    EXPECT_TELLING(in.is_open(), path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A document's text as a person reads it: where its lines break says nothing.
std::string textOf(const std::string& path) {
    std::string out;
    for (const char c : fileOf(path)) {
        const bool space = std::isspace(static_cast<unsigned char>(c)) != 0;
        if (!space) {
            out += c;
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
    }
    return out;
}

bool has(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

std::string english(const char* key) {
    Json words;
    EXPECT(jsonParse(fileOf("web/lang/en.json"), words));
    return jsonStr(words, key);
}

// Every client sends a person to it by this name.
void testTheSwitchHasOneName() {
    TEST("the switch has the name every client gives it, in the page, the trays and the documents");
    const std::string label = "Allow screen and sound";
    EXPECT_EQ(english("settings.screen.label"), label);
    for (const char* path :
         {"web/index.html", "src/platform/windows/tray.cpp", "src/platform/linux/tray.cpp",
          "PRIVACY.md", "README.md", "docs/WINDOWS.md", "CHANGELOG.md"}) {
        EXPECT_TELLING(has(textOf(path), label), path);
    }
    // Title case, as in every menu of a Mac.
    EXPECT(has(fileOf("src/platform/macos/tray.mm"), "Allow Screen and Sound"));
}

void testTheDocumentsNameThePort() {
    TEST("every document that names Satellite's ports names the lane's");
    const std::string input = std::to_string(DEFAULT_UDP_PORT);
    const std::string lane = std::to_string(DEFAULT_SCREEN_PORT);
    for (const char* path :
         {"README.md", "CONTRIBUTING.md", "SECURITY.md", "docs/ARCHITECTURE.md", "docs/WINDOWS.md",
          "docs/contract.md", "packaging/debian/satellite.1", "satellite.manifest.in",
          "packaging/flatpak/io.github.tinkernorth.satellite.yml", "installer.iss"}) {
        const std::string text = fileOf(path);
        EXPECT_TELLING(has(text, input) && has(text, lane), path);
    }
}

void testItIsOffUntilTheOwnerTurnsItOn() {
    TEST("the switch is off until the owner turns it on, as the privacy policy says");
    EXPECT(!Config{}.allowScreen);
    EXPECT(has(textOf("PRIVACY.md"), "It is off until you turn it on."));
}

} // namespace

int main() {
    return satellite::test::runMain("test_screen_words", [] {
        testTheSwitchHasOneName();
        testTheDocumentsNameThePort();
        testItIsOffUntilTheOwnerTurnsItOn();
    });
}
