// SPDX-License-Identifier: LGPL-3.0-or-later
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <string>

#include "test_util.h"

using Json = nlohmann::json;

static std::string webPath(const std::string& relative) {
    return std::string(WEB_DIR) + "/" + relative;
}

static std::string readFileAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    return {(std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()};
}

static std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static bool containsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    return toLowerAscii(haystack).find(toLowerAscii(needle)) != std::string::npos;
}

static void test_tokens_stylesheet_bundled_and_loaded_first() {
    TEST(
        "web tokens contract: web/dish-tokens.css exists and defines Light + Dark + System themes");
    const std::string tokens = readFileAll(webPath("dish-tokens.css"));
    EXPECT(!tokens.empty());
    EXPECT(tokens.find("[data-theme=\"dark\"]") != std::string::npos);
    EXPECT(tokens.find("[data-theme=\"light\"]") != std::string::npos);
    EXPECT(tokens.find("prefers-color-scheme: light") != std::string::npos);
    EXPECT(tokens.find("--dish-font-sans:") != std::string::npos);
    EXPECT(tokens.find("--dish-font-mono:") != std::string::npos);
    EXPECT(tokens.find("--dish-primary:") != std::string::npos);
    EXPECT(tokens.find("--dish-surface-dim:") != std::string::npos);

    TEST("web tokens contract: web/index.html loads dish-tokens.css before style.css");
    const std::string html = readFileAll(webPath("index.html"));
    const size_t tokensPos = html.find("href=\"dish-tokens.css\"");
    const size_t stylePos = html.find("href=\"style.css\"");
    EXPECT(tokensPos != std::string::npos);
    EXPECT(stylePos != std::string::npos);
    EXPECT(tokensPos < stylePos);
}

static void test_zero_google_fonts_and_zero_raw_color_literals() {
    TEST("web tokens contract: zero Google Fonts URLs in CSS/HTML");
    for (const char* file : {"dish-tokens.css", "style.css", "index.html"}) {
        const std::string content = readFileAll(webPath(file));
        EXPECT(!content.empty());
        EXPECT(!containsCaseInsensitive(content, "fonts.googleapis.com"));
        EXPECT(!containsCaseInsensitive(content, "fonts.gstatic.com"));
    }

    TEST("web tokens contract: style.css binds --font-sans and --font-mono to Dish tokens");
    const std::string css = readFileAll(webPath("style.css"));
    EXPECT(css.find("--font-sans: var(--dish-font-sans);") != std::string::npos);
    EXPECT(css.find("--font-mono: var(--dish-font-mono);") != std::string::npos);

    TEST("web tokens contract: zero raw hex or rgb()/rgba() color literals in style.css and "
         "index.html");
    const std::regex rawColor("#[0-9a-fA-F]{3,8}\\b|rgba?\\(");
    for (const char* file : {"style.css", "index.html"}) {
        const std::string content = readFileAll(webPath(file));
        std::smatch m;
        const bool hasRawColor = std::regex_search(content, m, rawColor);
        if (hasRawColor) {
            std::cerr << "    raw color literal in " << file << ": " << m.str() << "\n";
        }
        EXPECT(!hasRawColor);
    }
}

static void test_support_dish_and_zero_donate_ui_copy() {
    TEST("web tokens contract: zero 'Donate' or 'Support Satellite' UI strings in en.json values");
    const Json en = Json::parse(readFileAll(webPath("lang/en.json")));
    EXPECT(en.is_object());
    for (const auto& [key, value] : en.items()) {
        if (!value.is_string()) continue;
        const std::string text = value.get<std::string>();
        const bool hasDonate = containsCaseInsensitive(text, "donate");
        const bool hasSupportSatellite = containsCaseInsensitive(text, "support satellite");
        if (hasDonate || hasSupportSatellite) {
            std::cerr << "    legacy copy in en.json[" << key << "]: " << text << "\n";
        }
        EXPECT(!hasDonate);
        EXPECT(!hasSupportSatellite);
    }
    EXPECT_EQ(en.at("header.donate").get<std::string>(), std::string("Support Dish"));
    EXPECT_EQ(en.at("donate.title").get<std::string>(), std::string("Support Dish"));

    TEST("web tokens contract: index.html uses 'Support Dish' (zero visible 'Donate') and places "
         "/support last in nav");
    const std::string html = readFileAll(webPath("index.html"));
    EXPECT(html.find("Support Dish") != std::string::npos);
    EXPECT(!containsCaseInsensitive(html, "Support Satellite"));
    EXPECT(!containsCaseInsensitive(html, "title=\"Donate\""));
    EXPECT(!containsCaseInsensitive(html, "alt=\"Donate\""));
    EXPECT(!containsCaseInsensitive(html, ">Donate<"));
    EXPECT(html.find("navigate('/support')") != std::string::npos);
    EXPECT(html.find("navigate('/donate')") == std::string::npos);

    // Every header nav block that contains navigate('/support') must put it on
    // the last button before the closing </div> of the button bar.
    const std::regex navBlock("<div style=\"display:flex;gap:8px\">([\\s\\S]*?)</div>");
    int supportBars = 0;
    for (std::sregex_iterator it(html.begin(), html.end(), navBlock), end; it != end; ++it) {
        const std::string inner = (*it)[1].str();
        const size_t supPos = inner.find("navigate('/support')");
        if (supPos == std::string::npos) continue;
        ++supportBars;
        const size_t nextButton = inner.find("<button", supPos);
        EXPECT(nextButton == std::string::npos);
    }
    EXPECT(supportBars >= 4);
}

static void test_stale_support_claims_removed() {
    TEST(
        "web tokens contract: stale EV cert and upcoming macOS claims removed; all 6 repos listed");
    const std::string html = readFileAll(webPath("index.html"));
    const std::string enText = readFileAll(webPath("lang/en.json"));
    for (const std::string* doc : {&html, &enText}) {
        EXPECT(!containsCaseInsensitive(*doc, "EV certificate"));
        EXPECT(!containsCaseInsensitive(*doc, "upcoming macOS"));
        for (const char* repo :
             {"satellite", "dish-android", "dish-ios", "dish-mac", "dish-windows", "dish-linux"}) {
            EXPECT(doc->find(std::string("github.com/TinkerNorth/") + repo) != std::string::npos);
        }
    }
}

static void test_controls_meter_and_themes_wired() {
    TEST(
        "web tokens contract: Allow mouse control and Theme selector wired across HTML/JS/locales");
    const std::string html = readFileAll(webPath("index.html"));
    const std::string settingsJs = readFileAll(webPath("settings.js"));
    const std::string commonJs = readFileAll(webPath("common.js"));
    const std::string css = readFileAll(webPath("style.css"));
    const std::string dashboardJs = readFileAll(webPath("dashboard.js"));

    EXPECT(html.find("id=\"settings-allowMouseControl\"") != std::string::npos);
    EXPECT(html.find("Allow mouse control") != std::string::npos);
    EXPECT(settingsJs.find("settings-allowMouseControl") != std::string::npos);
    EXPECT(settingsJs.find("allowMouseControl") != std::string::npos);

    EXPECT(html.find("id=\"settings-theme\"") != std::string::npos);
    EXPECT(commonJs.find("data-theme") != std::string::npos);
    EXPECT(commonJs.find("setDishTheme") != std::string::npos);
    EXPECT(settingsJs.find("settings-theme") != std::string::npos);

    constexpr std::array<const char*, 6> kLocales = {"en", "bs", "de", "es", "fr", "pt-BR"};
    for (const char* loc : kLocales) {
        const Json dict = Json::parse(readFileAll(webPath(std::string("lang/") + loc + ".json")));
        EXPECT(dict.contains("settings.mouse.label"));
        EXPECT(dict.contains("settings.theme.label"));
        EXPECT(dict.contains("settings.theme.system"));
        EXPECT(dict.contains("settings.theme.light"));
        EXPECT(dict.contains("settings.theme.dark"));
        EXPECT(dict.contains("debug.tx.pointer-refused"));
    }

    TEST("web tokens contract: proportional 16-slot meter wired beside #controller-count and reset "
         "on 0 connections");
    EXPECT(html.find("id=\"controller-slot-meter\"") != std::string::npos);
    EXPECT(html.find("role=\"meter\"") != std::string::npos);
    EXPECT(html.find("aria-valuenow=\"0\"") != std::string::npos);
    EXPECT(html.find("aria-valuemax=\"16\"") != std::string::npos);
    EXPECT(html.find("aria-valuetext=\"0 / 16\"") != std::string::npos);
    EXPECT(css.find(".slot-meter") != std::string::npos);
    EXPECT(css.find("var(--dish-surface-dim)") != std::string::npos);
    EXPECT(css.find("var(--dish-primary)") != std::string::npos);
    EXPECT(dashboardJs.find("controller-slot-meter") != std::string::npos);
    EXPECT(dashboardJs.find("aria-valuenow") != std::string::npos);
    EXPECT(dashboardJs.find("aria-valuetext") != std::string::npos);
    // Verify the early-return 0-connection path resets the slot meter before returning.
    const size_t zeroBranch = dashboardJs.find("if (!d.connections || d.connections.length === 0)");
    EXPECT(zeroBranch != std::string::npos);
    if (zeroBranch != std::string::npos) {
        const size_t retPos = dashboardJs.find("return;", zeroBranch);
        EXPECT(retPos != std::string::npos);
        if (retPos != std::string::npos) {
            const std::string branchBody = dashboardJs.substr(zeroBranch, retPos - zeroBranch);
            EXPECT(branchBody.find("updateSlotMeter(0,") != std::string::npos);
        }
    }
}

static void test_pairing_restart_and_driver_banner_contracts() {
    TEST("web tokens contract: Path B pairing uses Accept/Decline and Restart modal defaults to "
         "Cancel");
    const Json en = Json::parse(readFileAll(webPath("lang/en.json")));
    EXPECT_EQ(en.at("pairreq.accept").get<std::string>(), std::string("Accept"));
    EXPECT_EQ(en.at("pairreq.deny").get<std::string>(), std::string("Decline"));

    const std::string html = readFileAll(webPath("index.html"));
    const size_t cancelBtn = html.find("id=\"restart-modal-cancel\"");
    const size_t confirmBtn = html.find("id=\"restart-modal-confirm\"");
    EXPECT(cancelBtn != std::string::npos);
    EXPECT(confirmBtn != std::string::npos);
    EXPECT(cancelBtn < confirmBtn);

    const std::string updatesJs = readFileAll(webPath("updates.js"));
    EXPECT(updatesJs.find("restart-modal-cancel") != std::string::npos);
    EXPECT(updatesJs.find("cancelBtn.focus()") != std::string::npos);
    EXPECT(updatesJs.find("'Escape'") != std::string::npos);

    TEST("web tokens contract: Linux monochrome symbolic tray icon exists");
    const std::string symSvg = readFileAll(webPath("dish-satellite-symbolic.svg"));
    EXPECT(!symSvg.empty());
    EXPECT(symSvg.find("<svg") != std::string::npos);
    EXPECT(symSvg.find("#bebebe") != std::string::npos);

    TEST("web tokens contract: #driver-banner handles uinput/machid and hides unentitled none");
    const std::string dashboardJs = readFileAll(webPath("dashboard.js"));
    EXPECT(dashboardJs.find("'uinput'") != std::string::npos);
    EXPECT(dashboardJs.find("'machid'") != std::string::npos);
    EXPECT(dashboardJs.find("rows.length !== 2") == std::string::npos);
}

int main() {
    return satellite::test::runMain("test_web_tokens_contract", [] {
        std::cout << "Running web tokens contract tests...\n\n";
        test_tokens_stylesheet_bundled_and_loaded_first();
        test_zero_google_fonts_and_zero_raw_color_literals();
        test_support_dish_and_zero_donate_ui_copy();
        test_stale_support_claims_removed();
        test_controls_meter_and_themes_wired();
        test_pairing_restart_and_driver_banner_contracts();
    });
}
