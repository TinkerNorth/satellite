// SPDX-License-Identifier: LGPL-3.0-or-later
// core/file_notice.h: each trouble with Satellite's own files has its row, and the page words for
// it in every language.
#include "core/catalog.h"
#include "core/file_notice.h"
#include "core/json.h"
#include "test_util.h"

#include <fstream>
#include <iterator>
#include <set>
#include <string>

using namespace satellite;

namespace {

Json wordsOf(const std::string& locale) {
    std::ifstream in(std::string(WEB_LANG_DIR) + "/" + locale + ".json", std::ios::binary);
    Json out;
    EXPECT_TELLING(
        jsonParse(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()),
                  out),
        locale);
    return out;
}

void testTheTable() {
    TEST("a trouble's row is its own, and no two have one name");
    std::set<std::string> names;
    for (size_t i = 0; i < FILE_TROUBLES.size(); ++i) {
        EXPECT_EQ(static_cast<size_t>(FILE_TROUBLES[i].trouble), i);
        EXPECT(&rowOf(FILE_TROUBLES[i].trouble) == &FILE_TROUBLES[i]);
        names.insert(FILE_TROUBLES[i].name);
    }
    EXPECT_EQ(names.size(), FILE_TROUBLES.size());

    TEST("what cannot be read lasts, and what was damaged or missing has happened");
    for (const FileTroubleRow& row : FILE_TROUBLES) {
        const std::string name = row.name;
        const bool isUnread = name.ends_with("-unread") || name.ends_with("-unsaved");
        EXPECT_TELLING(row.lasts == isUnread, name);
    }
}

void testTheWords() {
    for (const std::string& locale : catalogLocales()) {
        TEST(locale + " has words for every trouble, and no others");
        const Json words = wordsOf(locale);
        for (const FileTroubleRow& row : FILE_TROUBLES) {
            const std::string said = jsonStr(words, (std::string("files.") + row.name).c_str());
            EXPECT_TELLING((said == row.english) == (locale == "en") && !said.empty(),
                           row.name << ": " << said);
        }
        size_t count = 0;
        for (const auto& [key, word] : words.items()) count += key.starts_with("files.") ? 1 : 0;
        EXPECT_EQ(count, FILE_TROUBLES.size());
    }
}

void testTheLog() {
    TEST("the log says the same, and where the file is");
    EXPECT_EQ(logLineOf({FileTrouble::SettingsGone, "/home/me/config.json"}),
              std::string("The settings file was missing. Satellite started from its copy. "
                          "(/home/me/config.json)"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_file_notice", [] {
        testTheTable();
        testTheWords();
        testTheLog();
    });
}
