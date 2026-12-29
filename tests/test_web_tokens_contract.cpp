// SPDX-License-Identifier: LGPL-3.0-or-later
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "test_util.h"

using Json = nlohmann::json;

static std::string webPath(const std::string& relative) {
    return std::string(WEB_DIR) + "/" + relative;
}

static std::string normalizeLineEndings(const std::string& text) {
    if (text.find('\r') == std::string::npos) return text;
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') continue;
            out.push_back('\n');
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

static std::string readFileAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    const std::string raw{(std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()};
    return normalizeLineEndings(raw);
}

static std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static bool containsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    return toLowerAscii(haystack).find(toLowerAscii(needle)) != std::string::npos;
}

static std::string cssBlock(const std::string& css, const std::string& selector) {
    const std::string normalizedCss = normalizeLineEndings(css);
    const std::string needle = normalizeLineEndings(selector) + " {";
    const size_t pos = normalizedCss.find(needle);
    if (pos == std::string::npos) return "";
    const size_t open = pos + needle.size() - 1;
    int depth = 1;
    size_t i = open + 1;
    while (i < normalizedCss.size() && depth > 0) {
        if (normalizedCss[i] == '{') {
            ++depth;
        } else if (normalizedCss[i] == '}') {
            --depth;
        }
        ++i;
    }
    return depth == 0 ? normalizedCss.substr(open + 1, i - open - 2) : "";
}

static void test_tokens_stylesheet_bundled_and_loaded_first() {
    TEST(
        "web tokens contract: web/dish-tokens.css exists and defines Light + Dark + System themes");
    const std::string tokens = readFileAll(webPath("dish-tokens.css"));
    EXPECT(!tokens.empty());
    EXPECT(tokens.find("[data-theme=\"dark\"]") != std::string::npos);
    EXPECT(tokens.find("[data-theme=\"light\"]") != std::string::npos);
    EXPECT(tokens.find("prefers-color-scheme: light") != std::string::npos);
    for (const char* tok : {
             "--dish-font-sans:",
             "--dish-font-mono:",
             "--dish-primary:",
             "--dish-surface-dim:",
             "--dish-pulse-on-fill:",
             "--dish-primary-outline:",
             "--dish-success-outline:",
             "--dish-warning-outline:",
             "--dish-error-outline:",
             "--dish-pulse-outline:",
             "--dish-size-web-header:",
             "--dish-size-web-header-compact:",
             "--dish-layout-satellite-rail-width:",
             "--dish-telemetry-hud-scrim:",
             "--dish-telemetry-hud-border:",
             "--dish-telemetry-hud-text:",
             "--dish-telemetry-hud-muted:",
             "--dish-play-pill-surface:",
             "--dish-qr-quiet-zone:",
             "--dish-qr-module:",
         }) {
        EXPECT(tokens.find(tok) != std::string::npos);
    }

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

    TEST("web tokens contract: zero raw hex, rgb()/rgba(), or color-mix() in style.css and "
         "index.html");
    const std::regex rawColor("#[0-9a-fA-F]{3,8}\\b|rgba?\\(|color-mix\\(");
    for (const char* file : {"style.css", "index.html"}) {
        const std::string content = readFileAll(webPath(file));
        std::smatch m;
        const bool hasRawColor = std::regex_search(content, m, rawColor);
        if (hasRawColor) {
            std::cerr << "    forbidden color literal in " << file << ": " << m.str() << "\n";
        }
        EXPECT(!hasRawColor);
    }

    TEST("web tokens contract: every var(--...) referenced in style.css is defined in "
         "dish-tokens.css or style.css (zero undefined custom properties)");
    const std::string tokens = readFileAll(webPath("dish-tokens.css"));
    std::set<std::string> definedVars;
    const std::regex defRe("(--[a-zA-Z0-9_-]+)\\s*:");
    for (const std::string* src : {&tokens, &css}) {
        for (std::sregex_iterator it(src->begin(), src->end(), defRe), end; it != end; ++it) {
            definedVars.insert((*it)[1].str());
        }
    }
    const std::regex refRe("var\\(\\s*(--[a-zA-Z0-9_-]+)");
    for (std::sregex_iterator it(css.begin(), css.end(), refRe), end; it != end; ++it) {
        const std::string name = (*it)[1].str();
        if (!definedVars.contains(name)) {
            std::cerr << "    undefined CSS variable in style.css: " << name << "\n";
            EXPECT(false);
        }
    }
}

static void test_persistent_app_shell_and_support_dish() {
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

    TEST("web tokens contract: D-081 persistent 4-tab App Shell, Support Dish last, zero "
         "#donate-bar, zero inline header flex hacks");
    const std::string html = readFileAll(webPath("index.html"));
    const std::string css = readFileAll(webPath("style.css"));
    const std::string routerJs = readFileAll(webPath("js/views/router.js"));

    EXPECT(html.find("Support Dish") != std::string::npos);
    EXPECT(!containsCaseInsensitive(html, "Support Satellite"));
    EXPECT(!containsCaseInsensitive(html, "title=\"Donate\""));
    EXPECT(!containsCaseInsensitive(html, "alt=\"Donate\""));
    EXPECT(!containsCaseInsensitive(html, ">Donate<"));
    EXPECT(html.find("data-nav=\"/support\"") != std::string::npos);
    EXPECT(html.find("data-nav=\"/donate\"") == std::string::npos);
    EXPECT(html.find("navigate('/donate')") == std::string::npos);
    EXPECT(html.find("style=\"display:flex;gap:8px\"") == std::string::npos);
    EXPECT(html.find("style=") == std::string::npos);
    EXPECT(html.find("data-i18n-html") == std::string::npos);
    EXPECT(html.find("<script type=\"module\" src=\"app.js\"></script>") != std::string::npos);
    EXPECT(css.find("[hidden] {\n  display: none !important;\n}") != std::string::npos);

    // Floating #donate-bar is permanently retired (N-9).
    EXPECT(html.find("id=\"donate-bar\"") == std::string::npos);
    EXPECT(css.find(".donate-bar") == std::string::npos);
    EXPECT(routerJs.find("donate-bar") == std::string::npos);

    // Sticky #app-shell-header carries role="tablist" with 4 role="tab"s and
    // places #nav-support last inside <header>.
    const size_t headerStart =
        html.find("<header class=\"app-shell-header\" id=\"app-shell-header\"");
    const size_t headerEnd = html.find("</header>", headerStart);
    EXPECT(headerStart != std::string::npos);
    EXPECT(headerEnd != std::string::npos);
    if (headerStart != std::string::npos && headerEnd != std::string::npos) {
        const std::string header = html.substr(headerStart, headerEnd - headerStart);
        EXPECT(header.find("role=\"tablist\"") != std::string::npos);
        for (const char* tabId : {"id=\"tab-dashboard\"", "id=\"tab-settings\"", "id=\"tab-debug\"",
                                  "id=\"tab-diagnostics\""}) {
            EXPECT(header.find(tabId) != std::string::npos);
        }
        int roleTabCount = 0;
        const std::regex tabRole("role=\"tab\"");
        for (std::sregex_iterator it(header.begin(), header.end(), tabRole), end; it != end; ++it) {
            ++roleTabCount;
        }
        EXPECT_EQ(roleTabCount, 4);

        const size_t supportPos = header.find("id=\"nav-support\"");
        EXPECT(supportPos != std::string::npos);
        if (supportPos != std::string::npos) {
            EXPECT(header.find("<button", supportPos) == std::string::npos);
            EXPECT(header.find("<a ", supportPos) == std::string::npos);
        }
    }

    // Required Dish 1.0 views & modals exist.
    for (const char* reqId : {
             "id=\"view-dashboard\"",
             "id=\"view-settings\"",
             "id=\"view-debug\"",
             "id=\"view-diagnostics\"",
             "id=\"view-donate\"",
             "id=\"view-offline\"",
             "id=\"restart-modal\"",
             "id=\"forget-device-modal\"",
             "id=\"leave-guard-modal\"",
             "id=\"blank-confirm-modal\"",
             "id=\"toast-host\"",
             "id=\"shell-status-pill\"",
             "id=\"driver-summary-chip\"",
         }) {
        EXPECT(html.find(reqId) != std::string::npos);
    }

    // View lifecycle registry replaces showView monkey-patching.
    const std::string debugJs = readFileAll(webPath("js/views/debug_view.js"));
    const std::string logsJs = readFileAll(webPath("js/views/logs_view.js"));
    EXPECT(routerJs.find("function registerView(") != std::string::npos);
    EXPECT(debugJs.find("showView = function") == std::string::npos);
    EXPECT(logsJs.find("showView = function") == std::string::npos);
}

static void test_stale_support_claims_removed() {
    TEST("web tokens contract: stale EV cert and upcoming macOS claims removed; all 7 repos "
         "listed");
    const std::string html = readFileAll(webPath("index.html"));
    const std::string enText = readFileAll(webPath("lang/en.json"));
    for (const std::string* doc : {&html, &enText}) {
        EXPECT(!containsCaseInsensitive(*doc, "EV certificate"));
        EXPECT(!containsCaseInsensitive(*doc, "upcoming macOS"));
        for (const char* repo : {"satellite", "dish-android", "dish-ios", "dish-mac",
                                 "dish-windows", "dish-linux", "dish-chromecast"}) {
            EXPECT(doc->find(std::string("github.com/TinkerNorth/") + repo) != std::string::npos);
        }
    }
}

static void test_controls_meter_and_themes_wired() {
    TEST(
        "web tokens contract: Allow mouse control and Theme selector wired across HTML/JS/locales");
    const std::string html = readFileAll(webPath("index.html"));
    const std::string settingsJs = readFileAll(webPath("js/views/settings_view.js")) + "\n" +
                                   readFileAll(webPath("js/state/settings_model.js"));
    const std::string commonJs = readFileAll(webPath("js/views/dom.js"));
    const std::string css = readFileAll(webPath("style.css"));
    const std::string dashboardJs = readFileAll(webPath("js/views/controllers_view.js"));

    EXPECT(html.find("id=\"settings-allowMouseControl\"") != std::string::npos);
    EXPECT(html.find("id=\"settings-allowMouseControl\" checked") == std::string::npos);
    EXPECT(html.find("Allow keyboard and mouse control") != std::string::npos);
    EXPECT(html.find("id=\"settings-allowKeyboardControl\"") == std::string::npos);
    EXPECT(settingsJs.find("settings-allowMouseControl") != std::string::npos);
    EXPECT(settingsJs.find("allowKeyboardAndMouseControl") != std::string::npos);
    EXPECT(html.find("id=\"settings-allowReversePairingWhenWindowClosed\"") != std::string::npos);
    EXPECT(settingsJs.find("settings-allowReversePairingWhenWindowClosed") != std::string::npos);
    EXPECT(settingsJs.find("allowReversePairingWhenWindowClosed") != std::string::npos);

    for (const char* id :
         {"id=\"settings-allowScreen\"", "id=\"settings-screenPort\"",
          "id=\"settings-screenPort-error\" role=\"alert\"", "id=\"settings-screen-hint\"",
          "id=\"settings-screen-apps\"", "id=\"settings-screen-lines\"",
          "id=\"settings-btnScreenCheck\"", "id=\"settings-screen-result\" role=\"status\"",
          "id=\"screen-section\" hidden", "id=\"screen-stop\""}) {
        EXPECT(html.find(id) != std::string::npos);
    }
    EXPECT(html.find("id=\"settings-allowScreen\" checked") == std::string::npos);
    EXPECT(settingsJs.find("SETTINGS_OPTIN_KEYS = [\n"
                           "  'crashReporting', 'allowScreen', 'allowClipboardSync', "
                           "'allowRemoteSleep', 'gamestreamHost',\n]") != std::string::npos);

    EXPECT(html.find("id=\"settings-theme\"") != std::string::npos);
    EXPECT(commonJs.find("data-theme") != std::string::npos);
    EXPECT(commonJs.find("setDishTheme") != std::string::npos);
    EXPECT(settingsJs.find("settings-theme") != std::string::npos);

    constexpr std::array<const char*, 6> kLocales = {"en", "bs", "de", "es", "fr", "pt-BR"};
    for (const char* loc : kLocales) {
        const Json dict = Json::parse(readFileAll(webPath(std::string("lang/") + loc + ".json")));
        for (const char* key : {
                 "settings.mouse.label",
                 "settings.pairing.allow-anytime.label",
                 "settings.pairing.allow-anytime.hint",
                 "settings.screen.label",
                 "settings.screen.hint",
                 "settings.screen.check",
                 "settings.screen-port.label",
                 "settings.screen-port.error",
                 "settings.port.refused.ownPort",
                 "settings.port.refused.otherProgram",
                 "netinfo.port.screen",
                 "debug.rx.screen-heartbeat",
                 "debug.tx.screen-state",
                 "settings.theme.label",
                 "settings.theme.system",
                 "settings.theme.light",
                 "settings.theme.dark",
                 "debug.tx.pointer-refused",
                 "shell.tab.dashboard",
                 "shell.tab.diagnostics",
                 "devices.forget",
                 "devices.mouse.badge",
                 "modal.forget.title",
                 "modal.leave.title",
                 "loader.loading",
                 "loader.working",
             }) {
            EXPECT(dict.contains(key));
        }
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

// The heading keys of the Settings page's cards, from the top.
static std::vector<std::string> settingsCards(const std::string& html) {
    std::vector<std::string> titles;
    const std::regex card("<section class=\"surface-card settings-card\"[^>]*>\\s*"
                          "<h2 class=\"section-title\" data-i18n=\"([a-z0-9.-]+)\"");
    for (std::sregex_iterator it(html.begin(), html.end(), card), end; it != end; ++it) {
        titles.push_back((*it)[1].str());
    }
    return titles;
}

static void test_settings_cards_and_scoped_ports() {
    TEST("web tokens contract: the Settings cards stand in the design's order, the screen's and "
         "the sound's third");
    const std::string html = readFileAll(webPath("index.html"));
    const std::vector<std::string> cards = settingsCards(html);
    const std::vector<std::string> expected = {
        "settings.appearance.title",      "settings.input-audio.title", "settings.screen.title",
        "settings.network-startup.title", "settings.discovery.title",   "settings.updates.title",
        "settings.controller-db.title",   "settings.privacy.title",
    };
    EXPECT(cards == expected);

    TEST("web tokens contract: each port has a Save, an Undo, an alert and a status of its own, "
         "each button named after its field");
    for (const char* field : {"settings-udpPort", "settings-screenPort"}) {
        const std::string id = field;
        for (const std::string& part :
             {id + "-save", id + "-undo", id + "-error", id + "-status", id + "-label"}) {
            EXPECT(html.find("id=\"" + part + "\"") != std::string::npos);
        }
        for (const char* button : {"-save", "-undo"}) {
            std::string named = "aria-labelledby=\"" + id;
            named += button;
            named += " " + id + "-label\"";
            EXPECT(html.find(named) != std::string::npos);
        }
    }
}

static void test_pairing_modals_and_driver_banner_contracts() {
    TEST("web tokens contract: Path B pairing uses Accept/Decline and destructive modals default "
         "to Cancel/Stay");
    const Json en = Json::parse(readFileAll(webPath("lang/en.json")));
    EXPECT_EQ(en.at("pairreq.accept").get<std::string>(), std::string("Accept"));
    EXPECT_EQ(en.at("pairreq.deny").get<std::string>(), std::string("Decline"));

    const std::string html = readFileAll(webPath("index.html"));
    const size_t cancelBtn = html.find("id=\"restart-modal-cancel\"");
    const size_t confirmBtn = html.find("id=\"restart-modal-confirm\"");
    EXPECT(cancelBtn != std::string::npos);
    EXPECT(confirmBtn != std::string::npos);
    EXPECT(cancelBtn < confirmBtn);

    const size_t forgetCancel = html.find("id=\"forget-modal-cancel\"");
    const size_t forgetConfirm = html.find("id=\"forget-modal-confirm\"");
    EXPECT(forgetCancel != std::string::npos);
    EXPECT(forgetConfirm != std::string::npos);
    EXPECT(forgetCancel < forgetConfirm);

    const size_t leaveStay = html.find("id=\"leave-modal-stay\"");
    const size_t leaveDiscard = html.find("id=\"leave-modal-discard\"");
    EXPECT(leaveStay != std::string::npos);
    EXPECT(leaveDiscard != std::string::npos);
    EXPECT(leaveStay < leaveDiscard);

    const size_t blankRestore = html.find("id=\"blank-confirm-restore\"");
    const size_t blankKeep = html.find("id=\"blank-confirm-keep\"");
    EXPECT(blankRestore != std::string::npos);
    EXPECT(blankKeep != std::string::npos);
    EXPECT(blankRestore < blankKeep);

    const std::string updatesJs = readFileAll(webPath("js/views/updates_view.js"));
    const std::string modalJs = readFileAll(webPath("js/views/modal.js"));
    EXPECT(updatesJs.find("restart-modal-cancel") != std::string::npos);
    EXPECT(modalJs.find("focusTarget.focus()") != std::string::npos);
    EXPECT(modalJs.find("'Escape'") != std::string::npos);

    TEST("web tokens contract: Linux monochrome symbolic tray icons exist");
    const std::string symSvg = readFileAll(webPath("dish-satellite-symbolic.svg"));
    EXPECT(!symSvg.empty());
    EXPECT(symSvg.find("<svg") != std::string::npos);
    EXPECT(symSvg.find("#bebebe") != std::string::npos);
    const std::string attnSvg = readFileAll(webPath("dish-satellite-attention-symbolic.svg"));
    EXPECT(!attnSvg.empty());
    EXPECT(attnSvg.find("<svg") != std::string::npos);
    EXPECT(attnSvg.find("#bebebe") != std::string::npos);

    TEST("web tokens contract: #driver-banner handles uinput/machid, hides unentitled none, and "
         "surfaces backend + Mouse chips");
    const std::string dashboardJs = readFileAll(webPath("js/state/dashboard_model.js")) + "\n" +
                                    readFileAll(webPath("js/views/driver_banner_view.js")) + "\n" +
                                    readFileAll(webPath("js/views/controllers_view.js")) + "\n" +
                                    readFileAll(webPath("js/views/devices_view.js"));
    EXPECT(dashboardJs.find("'uinput'") != std::string::npos);
    EXPECT(dashboardJs.find("'machid'") != std::string::npos);
    EXPECT(dashboardJs.find("rows.length !== 2") == std::string::npos);
    EXPECT(dashboardJs.find("ctrl.backend") != std::string::npos);
    EXPECT(dashboardJs.find("conn.mouseControlGranted === true") != std::string::npos);
    EXPECT(dashboardJs.find("openForgetDeviceModal") != std::string::npos);
}

constexpr std::array<const char*, 9> kFlexWrapSelectors = {
    "\n.btn-row",     "\n.row",         "\n.app-shell-header-inner",
    "\n.device-item", "\n.ctrl-item",   "\n.ctrl-chips",
    "\n.stat",        "\n.dash-notice", "\n.log-filters,\n.log-actions",
};

constexpr const char* kUpdateBannerErrorTitleSelector =
    "\n.update-banner.update-banner-error .update-banner-title,\n"
    ".update-banner.update-banner-success .update-banner-title";
constexpr const char* kUpdateBannerErrorLinkSelector =
    "\n.update-banner.update-banner-error .btn-link,\n"
    ".update-banner.update-banner-success .btn-link";

constexpr std::array<const char*, 34> kTranslucentTintSelectors = {
    "\n.btn-danger",
    "\n.dash-notice",
    "\n.dash-notice-close",
    "\n.backend-alert",
    "\n.backend-alert .btn-link",
    "\n.backend-label",
    "\n.backend-err-text",
    "\n.surface-card-warning .section-title,\n.surface-card-warning .hint",
    "\n.driver-banner",
    "\n.driver-banner .btn-link",
    "\n.driver-banner-title",
    "\n.driver-list li",
    "\n.driver-list .driver-row-warn,\n.driver-list .driver-row-err",
    "\n.driver-banner-detail",
    "\n.ctrl-motion.motion-on",
    "\n.ctrl-motion.motion-nosink",
    "\n.ctrl-battery.battery-charging",
    "\n.ctrl-battery.battery-low",
    "\n.ctrl-battery.battery-crit",
    "\n.ctrl-touchpad.touchpad-nosurface",
    "\n.ctrl-test-chip.test-sent",
    "\n.state-active,\n.state-live,\n.state-quiet",
    "\n.state-notResponding,\n.state-updateDish,\n.state-disabled",
    "\n.state-failed",
    "\n.update-banner",
    "\n.update-banner-detail",
    "\n.update-banner-progress-text",
    "\n.update-banner-hint",
    "\n.update-banner-alert",
    kUpdateBannerErrorTitleSelector,
    kUpdateBannerErrorLinkSelector,
    "\n.modal-warning",
    "\n.screen-blank-confirm",
    "\n.donate-way:hover .donate-blurb,\n.donate-way:hover .donate-way-meta dt",
};

static void expectFlexWrapRules(const std::string& css) {
    for (const char* selector : kFlexWrapSelectors) {
        const std::string rule = cssBlock(css, selector);
        EXPECT(!rule.empty());
        EXPECT(rule.find("flex-wrap: wrap;") != std::string::npos);
    }
}

static void test_d080_and_d081_responsive_layout_and_touch_contracts() {
    const std::string tokens = readFileAll(webPath("dish-tokens.css"));
    const std::string html = readFileAll(webPath("index.html"));
    const std::string css = readFileAll(webPath("style.css"));

    TEST("web tokens contract: D-080 layout tokens and 12px type floor present in dish-tokens.css");
    for (const char* tok : {
             "--dish-layout-window-medium:",
             "--dish-layout-window-expanded:",
             "--dish-layout-window-large:",
             "--dish-layout-window-xlarge:",
             "--dish-layout-window-height-compact:",
             "--dish-layout-window-height-medium:",
             "--dish-layout-card-min-width:",
             "--dish-layout-content-max-reading:",
             "--dish-layout-content-max-grid:",
             "--dish-layout-sheet-max-width:",
             "--dish-layout-window-min-width:",
             "--dish-layout-window-min-height:",
             "--dish-layout-window-default-width:",
             "--dish-layout-window-default-height:",
             "--dish-layout-desktop-card-width:",
             "--dish-layout-setup-column:",
             "--dish-layout-satellite-rail-width:",
         }) {
        EXPECT(tokens.find(tok) != std::string::npos);
    }
    EXPECT(tokens.find("--dish-type-caption-size: 0.75rem;") != std::string::npos);
    EXPECT(tokens.find("--dish-type-eyebrow-size: 0.75rem;") != std::string::npos);
    EXPECT(tokens.find("--dish-type-mono-detail-size: 0.75rem;") != std::string::npos);

    TEST("web tokens contract: style.css binds every font-size to Dish type tokens (only coarse "
         "16px iOS zoom guard allowed) and never drops below 12px");
    const std::string coarseBlock = cssBlock(css, "\n@media (pointer: coarse)");
    const std::regex anyFontSize("font-size:\\s*([^;]+);");
    int literalSixteenCount = 0;
    for (std::sregex_iterator it(css.begin(), css.end(), anyFontSize), end; it != end; ++it) {
        const std::string val = (*it)[1].str();
        if (val.rfind("var(--dish-type-", 0) == 0) continue;
        if (val == "16px" && coarseBlock.find("font-size: 16px;") != std::string::npos) {
            ++literalSixteenCount;
            continue;
        }
        std::cerr << "    off-ramp font-size literal in style.css: " << it->str() << "\n";
        EXPECT(false);
    }
    EXPECT_EQ(literalSixteenCount, 1);

    const std::regex pxFontSize("font-size:\\s*([0-9]+(?:\\.[0-9]+)?)px");
    for (std::sregex_iterator it(css.begin(), css.end(), pxFontSize), end; it != end; ++it) {
        const double px = std::stod((*it)[1].str());
        EXPECT(px >= 12.0);
    }

    TEST("web tokens contract: D-080/D-081 viewport-fit=cover, 100dvh, sticky shell safe-area "
         "insets, and centered offline shell");
    const std::regex viewportMeta("<meta\\s+name=\"viewport\"[^>]*viewport-fit=cover[^>]*>");
    EXPECT(std::regex_search(html, viewportMeta));

    const std::string bodyRule = cssBlock(css, "\nbody");
    EXPECT(!bodyRule.empty());
    EXPECT(bodyRule.find("min-height: 100dvh;") != std::string::npos);

    const std::string headerRule = cssBlock(css, "\n.app-shell-header");
    EXPECT(!headerRule.empty());
    EXPECT(headerRule.find("position: sticky;") != std::string::npos);
    EXPECT(headerRule.find("min-height: var(--dish-size-web-header);") != std::string::npos);
    EXPECT(headerRule.find("env(safe-area-inset-top)") != std::string::npos);
    EXPECT(headerRule.find("env(safe-area-inset-right)") != std::string::npos);
    EXPECT(headerRule.find("env(safe-area-inset-left)") != std::string::npos);

    const std::string supportLinkRule = cssBlock(css, "\n.shell-support-link");
    EXPECT(supportLinkRule.find("background: var(--dish-pulse-fill);") != std::string::npos);
    EXPECT(supportLinkRule.find("color: var(--dish-pulse-on-fill);") != std::string::npos);
    EXPECT(supportLinkRule.find("var(--dish-pulse-outline)") != std::string::npos);

    const std::string mainRule = cssBlock(css, "\n.app-shell-main");
    EXPECT(!mainRule.empty());
    EXPECT(mainRule.find("env(safe-area-inset-right)") != std::string::npos);
    EXPECT(mainRule.find("env(safe-area-inset-bottom)") != std::string::npos);
    EXPECT(mainRule.find("env(safe-area-inset-left)") != std::string::npos);

    const std::string offlineShellRule = cssBlock(css, "\n.view-offline-shell");
    EXPECT(offlineShellRule.find("align-items: safe center;") != std::string::npos);
    EXPECT(offlineShellRule.find("justify-content: safe center;") != std::string::npos);
    const std::string offlineCardRule = cssBlock(css, "\n.offline-card");
    EXPECT(offlineCardRule.find("max-width: var(--dish-layout-sheet-max-width);") !=
           std::string::npos);
    EXPECT(offlineCardRule.find("margin: auto;") != std::string::npos);

    TEST("web tokens contract: D-080/D-081 bounded views, asymmetric 360px rail, and compact "
         "height shell");
    EXPECT(css.find("width: 440px") == std::string::npos);
    EXPECT(css.find("width: 560px") == std::string::npos);
    EXPECT(cssBlock(css, "\n.view-wide").find("max-width: var(--dish-layout-content-max-grid);") !=
           std::string::npos);
    EXPECT(cssBlock(css, "\n.view-reading")
               .find("max-width: var(--dish-layout-content-max-reading);") != std::string::npos);

    EXPECT(html.find("class=\"dashboard-grid\"") != std::string::npos);
    const std::string twoColBlock =
        cssBlock(css, "@media (min-width: 840px), (min-width: 640px) and (max-height: 480px)");
    EXPECT(!twoColBlock.empty());
    EXPECT(twoColBlock.find("repeat(2, minmax(0, 1fr))") != std::string::npos);

    const std::string largeBlock = cssBlock(css, "\n@media (min-width: 1200px)");
    EXPECT(!largeBlock.empty());
    EXPECT(largeBlock.find("var(--dish-layout-satellite-rail-width)") != std::string::npos);

    const std::string compactHeightBlock = cssBlock(css, "\n@media (max-height: 480px)");
    EXPECT(!compactHeightBlock.empty());
    EXPECT(compactHeightBlock.find("var(--dish-size-web-header-compact)") != std::string::npos);
    EXPECT(compactHeightBlock.find(".modal-card") != std::string::npos);

    TEST("web tokens contract: D-080 height-resilient scrollable modal");
    const std::string modalOverlayRule = cssBlock(css, "\n.modal-overlay");
    EXPECT(modalOverlayRule.find("overflow-y: auto;") != std::string::npos);
    EXPECT(modalOverlayRule.find("align-items: safe center;") != std::string::npos);
    EXPECT(modalOverlayRule.find("env(safe-area-inset-top)") != std::string::npos);
    EXPECT(modalOverlayRule.find("env(safe-area-inset-bottom)") != std::string::npos);

    const std::string modalCardRule = cssBlock(css, "\n.modal-card");
    EXPECT(modalCardRule.find("width: 100%;") != std::string::npos);
    EXPECT(modalCardRule.find("max-width: var(--dish-layout-sheet-max-width);") !=
           std::string::npos);
    EXPECT(modalCardRule.find("max-height: calc(100dvh - 32px") != std::string::npos);
    EXPECT(modalCardRule.find("overflow-y: auto;") != std::string::npos);

    TEST("web tokens contract: D-080 flex-wrap, narrow-width chart/log, reduced-motion and "
         "overflow guards");
    expectFlexWrapRules(css);
    EXPECT(cssBlock(css, "\n.device-name").find("overflow-wrap: anywhere;") != std::string::npos);
    EXPECT(cssBlock(css, "\n.device-meta").find("overflow-wrap: anywhere;") != std::string::npos);
    EXPECT(cssBlock(css, "\n.debug-stat-value").find("overflow-wrap: anywhere;") !=
           std::string::npos);
    EXPECT(cssBlock(css, "\n.toggle-row").find("gap:") != std::string::npos);
    EXPECT(cssBlock(css, "\n.switch").find("flex-shrink: 0;") != std::string::npos);

    const std::string chartColRule = cssBlock(css, "\n.chart-col");
    EXPECT(chartColRule.find("min-width: 0;") != std::string::npos);
    EXPECT(chartColRule.find("min-width: 3px;") == std::string::npos);

    const std::string logContainerRule = cssBlock(css, "\n.log-container");
    EXPECT(logContainerRule.find("clamp(200px, 48dvh, 520px)") != std::string::npos);
    EXPECT(logContainerRule.find("overflow: auto;") != std::string::npos);

    const std::string reducedMotionBlock =
        cssBlock(css, "\n@media (prefers-reduced-motion: reduce)");
    EXPECT(!reducedMotionBlock.empty());
    EXPECT(reducedMotionBlock.find(".loading-favicon") != std::string::npos);
    EXPECT(reducedMotionBlock.find(".loading-icon::before") != std::string::npos);
    EXPECT(reducedMotionBlock.find(".pipe-stage") != std::string::npos);
    EXPECT(reducedMotionBlock.find(".chart-seg") != std::string::npos);

    TEST("web tokens contract: D-080 coarse-pointer 44px touch targets and 16px iOS zoom guard");
    EXPECT(!coarseBlock.empty());
    EXPECT(coarseBlock.find("min-height: var(--dish-size-target-ios);") != std::string::npos);
    EXPECT(coarseBlock.find("min-width: var(--dish-size-target-ios);") != std::string::npos);
    EXPECT(coarseBlock.find(".shell-tab") != std::string::npos);
    EXPECT(coarseBlock.find(".shell-support-link") != std::string::npos);
    EXPECT(coarseBlock.find(".switch") != std::string::npos);
    EXPECT(coarseBlock.find("font-size: 16px;") != std::string::npos);
    EXPECT(coarseBlock.find(".form-input") != std::string::npos);
    EXPECT(coarseBlock.find(".log-search-input") != std::string::npos);
    EXPECT(coarseBlock.find(".row input[type=number]") != std::string::npos);
    EXPECT(coarseBlock.find("input") != std::string::npos);
    EXPECT(coarseBlock.find("select") != std::string::npos);
    EXPECT(coarseBlock.find("textarea") != std::string::npos);
}

static void expectBlockUsesTextColor(const std::string& css, const char* selector) {
    const std::string block = cssBlock(css, selector);
    if (block.empty()) { std::cerr << "    missing CSS block for selector: " << selector << "\n"; }
    EXPECT(!block.empty());
    const bool hasSafeText = block.find("color: var(--text);") != std::string::npos ||
                             block.find("color: var(--dish-on-surface);") != std::string::npos;
    if (!hasSafeText) {
        std::cerr << "    expected var(--text) or var(--dish-on-surface) in " << selector << "\n";
    }
    EXPECT(hasSafeText);
    for (const char* forbidden :
         {"color: var(--error);", "color: var(--warning);", "color: var(--success);",
          "color: var(--text-muted);", "color: var(--primary);"}) {
        if (block.find(forbidden) != std::string::npos) {
            std::cerr << "    forbidden translucent-tint text " << forbidden << " in " << selector
                      << "\n";
            EXPECT(false);
        }
    }
}

static void test_translucent_tint_contrast_guardrails() {
    const std::string css = readFileAll(webPath("style.css"));
    const std::string html = readFileAll(webPath("index.html"));
    const std::string routerJs = readFileAll(webPath("js/views/router.js"));

    TEST("web tokens contract: words on translucent *-fill tints use var(--text) / "
         "var(--dish-on-surface) (color.md AA/AAA guardrail)");
    for (const char* selector : kTranslucentTintSelectors) {
        expectBlockUsesTextColor(css, selector);
    }

    EXPECT(css.find(".driver-banner.driver-warn .driver-banner-title") == std::string::npos);
    EXPECT(css.find(".driver-banner.driver-err .driver-banner-title") == std::string::npos);

    const std::string updateBannerLink = cssBlock(css, "\n.update-banner .btn-link");
    EXPECT(updateBannerLink.find("color: var(--dish-on-primary-fill);") != std::string::npos);

    TEST("web tokens contract: .btn-donate heart uses currentColor CSS mask, tablist arrow-key "
         "focuses after navigate, and web UI has zero em dashes");
    const std::string maskRule = cssBlock(css, "\n.icon-heart-mask");
    EXPECT(maskRule.find("background-color: currentColor;") != std::string::npos);
    EXPECT(maskRule.find("mask: url(\"img/icons/heart-pink.svg\")") != std::string::npos);
    const size_t btnDonatePos = html.find("class=\"btn btn-donate\"");
    const size_t btnDonateEnd = html.find("</a>", btnDonatePos);
    EXPECT(btnDonatePos != std::string::npos && btnDonateEnd != std::string::npos);
    if (btnDonatePos != std::string::npos && btnDonateEnd != std::string::npos) {
        const std::string btnDonateHtml = html.substr(btnDonatePos, btnDonateEnd - btnDonatePos);
        EXPECT(btnDonateHtml.find("icon-heart-mask") != std::string::npos);
        EXPECT(btnDonateHtml.find("<img") == std::string::npos);
    }

    EXPECT(routerJs.find("navigate(dest, () => target.focus());") != std::string::npos);

    std::vector<std::filesystem::path> emDashFiles = {
        std::filesystem::path(WEB_DIR) / "index.html",
        std::filesystem::path(WEB_DIR) / "style.css",
    };
    for (const auto& entry : std::filesystem::recursive_directory_iterator(WEB_DIR)) {
        if (entry.is_regular_file() && entry.path().extension() == ".js") {
            emDashFiles.push_back(entry.path());
        }
    }
    EXPECT(emDashFiles.size() >= 30);
    for (const auto& path : emDashFiles) {
        const std::string content = readFileAll(path.string());
        const bool hasEmDash = content.find("\xE2\x80\x94") != std::string::npos;
        if (hasEmDash) { std::cerr << "    forbidden em dash in " << path.string() << "\n"; }
        EXPECT(!hasEmDash);
    }
}

static void test_all_six_locales_parity_and_support_copy() {
    TEST("web tokens contract: all 6 locales have identical key sets, _meta.locale, cross-platform "
         "hardware copy, and zero legacy donate strings");
    constexpr std::array<const char*, 6> kLocales = {"en", "bs", "de", "es", "fr", "pt-BR"};
    const Json en = Json::parse(readFileAll(webPath("lang/en.json")));
    EXPECT(en.is_object());
    std::set<std::string> enKeys;
    for (const auto& [k, _] : en.items()) enKeys.insert(k);
    EXPECT(en.contains("_meta.locale"));
    EXPECT_EQ(en.at("_meta.locale").get<std::string>(), std::string("en"));

    constexpr std::array<const char*, 18> kLegacyNeedles = {
        "donate",
        "spenden",
        "spende",
        "donaciones",
        "donaci\xC3\xB3n",
        "donar",
        "doa\xC3\xA7\xC3\xB5\x65s",
        "doa\xC3\xA7\xC3\xA3o",
        "doar",
        "doniranja",
        "donacije",
        "donacija",
        "donirati",
        "fa\xC3\xA7ons de donner",
        "faire de don",
        "votre don",
        "les dons",
        "support satellite",
    };

    for (const char* loc : kLocales) {
        const Json dict = Json::parse(readFileAll(webPath(std::string("lang/") + loc + ".json")));
        EXPECT(dict.is_object());
        EXPECT(dict.contains("_meta.locale"));
        EXPECT_EQ(dict.at("_meta.locale").get<std::string>(), std::string(loc));

        std::set<std::string> locKeys;
        for (const auto& [k, _] : dict.items()) locKeys.insert(k);
        if (locKeys != enKeys) {
            std::cerr << "    locale key mismatch in " << loc << ".json (" << locKeys.size()
                      << " vs en " << enKeys.size() << ")\n";
        }
        EXPECT(locKeys == enKeys);

        for (const auto& [key, value] : dict.items()) {
            if (!value.is_string()) continue;
            const std::string text = value.get<std::string>();
            EXPECT(text.find("\xE2\x80\x94") == std::string::npos);
            EXPECT(text.find('!') == std::string::npos);
            for (const char* needle : kLegacyNeedles) {
                if (containsCaseInsensitive(text, needle)) {
                    std::cerr << "    legacy donate term '" << needle << "' in " << loc << ".json["
                              << key << "]: " << text << "\n";
                    EXPECT(false);
                }
            }
        }

        const std::string hw = dict.at("donate.why.hardware").get<std::string>();
        for (const char* platform : {"Android", "iOS", "Windows", "Linux", "macOS"}) {
            if (hw.find(platform) == std::string::npos) {
                std::cerr << "    donate.why.hardware missing '" << platform << "' in " << loc
                          << ".json\n";
                EXPECT(false);
            }
        }
    }
}

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::filesystem::path p = std::filesystem::temp_directory_path() /
                                        ("satellite-web-tokens-" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        if (!ec) dir = p;
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        if (!dir.empty()) satellite::test::removeTestDir(dir);
    }
};

static std::string toCrlf(const std::string& lf) {
    std::string out;
    out.reserve(lf.size() + 4096);
    for (const char ch : lf) {
        if (ch == '\n') out.push_back('\r');
        out.push_back(ch);
    }
    return out;
}

static void test_crlf_line_endings_normalized_for_multiline_selectors() {
    TEST("web tokens contract: normalizeLineEndings turns CRLF and bare CR into LF");
    EXPECT_EQ(normalizeLineEndings(""), std::string(""));
    EXPECT_EQ(normalizeLineEndings("plain\nlines"), std::string("plain\nlines"));
    EXPECT_EQ(normalizeLineEndings("a\r\nb\rc\nd\r\n"), std::string("a\nb\nc\nd\n"));

    TEST("web tokens contract: cssBlock handles Windows CRLF checkouts across all multi-line "
         "selectors");
    const std::string crlfCss = toCrlf(readFileAll(webPath("style.css")));
    EXPECT(crlfCss.find("\r\n") != std::string::npos);
    expectFlexWrapRules(crlfCss);
    for (const char* selector : kTranslucentTintSelectors) {
        expectBlockUsesTextColor(crlfCss, selector);
    }
    const std::string crlfCoarse = cssBlock(crlfCss, "\n@media (pointer: coarse)");
    EXPECT(!crlfCoarse.empty());
    EXPECT(crlfCoarse.find('\r') == std::string::npos);
    const std::string crlfTwoCol =
        cssBlock(crlfCss, "@media (min-width: 840px), (min-width: 640px) and (max-height: 480px)");
    EXPECT(!crlfTwoCol.empty());
    EXPECT(crlfTwoCol.find('\r') == std::string::npos);

    TEST("web tokens contract: readFileAll normalizes CRLF CSS files read from disk");
    const TempDir temp;
    EXPECT(!temp.dir.empty());
    if (!temp.dir.empty()) {
        const std::filesystem::path fixture = temp.dir / "crlf-style.css";
        {
            std::ofstream out(fixture, std::ios::binary);
            EXPECT(out.is_open());
            out << "/* CRLF fixture */\r\n"
                << ".log-filters,\r\n"
                << ".log-actions {\r\n"
                << "  flex-wrap: wrap;\r\n"
                << "}\r\n"
                << ".surface-card-warning .section-title,\r\n"
                << ".surface-card-warning .hint {\r\n"
                << "  color: var(--text);\r\n"
                << "}\r\n";
        }
        const std::string loaded = readFileAll(fixture.string());
        EXPECT(!loaded.empty());
        EXPECT(loaded.find('\r') == std::string::npos);
        const std::string wrapBlock = cssBlock(loaded, "\n.log-filters,\n.log-actions");
        EXPECT(!wrapBlock.empty());
        EXPECT(wrapBlock.find("flex-wrap: wrap;") != std::string::npos);
        expectBlockUsesTextColor(loaded, "\n.surface-card-warning .section-title,\n"
                                         ".surface-card-warning .hint");
    }
}

static void test_best_in_class_os_web_craft_contracts() {
    const std::string tokens = readFileAll(webPath("dish-tokens.css"));
    const std::string html = readFileAll(webPath("index.html"));
    const std::string css = readFileAll(webPath("style.css"));
    const std::string themeInitJs = readFileAll(webPath("theme-init.js"));
    const std::string commonJs = readFileAll(webPath("js/views/dom.js")) + "\n" +
                                 readFileAll(webPath("js/views/modal.js")) + "\n" +
                                 readFileAll(webPath("js/client/http.js"));
    const std::string dashboardJs = readFileAll(webPath("js/views/driver_banner_view.js")) + "\n" +
                                    readFileAll(webPath("js/views/pairing_view.js"));
    const std::string settingsJs = readFileAll(webPath("js/views/settings_view.js"));
    const std::string logsJs = readFileAll(webPath("js/views/logs_view.js"));

    TEST("web tokens contract: color-scheme, synced theme-color meta, and external theme-init.js");
    EXPECT(tokens.find("color-scheme: dark;") != std::string::npos);
    EXPECT(tokens.find("color-scheme: light;") != std::string::npos);
    EXPECT(html.find("<meta name=\"theme-color\" content=\"\">") != std::string::npos);
    EXPECT(html.find("<script src=\"theme-init.js\"></script>") != std::string::npos);
    EXPECT(!themeInitJs.empty());
    EXPECT(themeInitJs.find("data-theme") != std::string::npos);
    EXPECT(commonJs.find("syncThemeColorMeta") != std::string::npos);
    EXPECT(commonJs.find("prefers-color-scheme: light") != std::string::npos);
    EXPECT(commonJs.find("--dish-background") != std::string::npos);

    TEST("web tokens contract: skip-link, sr-only view headings, modal inert locking, ARIA wiring");
    EXPECT(html.find("href=\"#app-shell-main\" class=\"skip-link\"") != std::string::npos);
    EXPECT(html.find("id=\"app-shell-main\" tabindex=\"-1\"") != std::string::npos);
    EXPECT(html.find("id=\"pair-request-live\"") != std::string::npos);
    EXPECT(html.find("id=\"btn-copy-pin\"") != std::string::npos);
    EXPECT(html.find("id=\"host-lan-row\"") != std::string::npos);
    EXPECT(html.find("id=\"btn-copy-lan\"") != std::string::npos);
    EXPECT(html.find("aria-expanded=\"false\" aria-controls=\"backend-guide\"") !=
           std::string::npos);
    EXPECT(html.find("aria-describedby=\"settings-udpPort-error\" aria-invalid=\"false\"") !=
           std::string::npos);
    EXPECT(html.find("id=\"settings-udpPort-error\" role=\"alert\"") != std::string::npos);

    for (const char* viewId : {"id=\"view-dashboard\"", "id=\"view-settings\"", "id=\"view-debug\"",
                               "id=\"view-diagnostics\""}) {
        const size_t pos = html.find(viewId);
        EXPECT(pos != std::string::npos);
        if (pos != std::string::npos) {
            const size_t h1Pos = html.find("<h1 class=\"sr-only\"", pos);
            EXPECT(h1Pos != std::string::npos && h1Pos - pos < 200);
        }
    }

    EXPECT(commonJs.find("setBackgroundInert") != std::string::npos);
    EXPECT(commonJs.find(".inert = ") != std::string::npos);
    EXPECT(commonJs.find("modal-open") != std::string::npos);
    EXPECT(commonJs.find("preferredScrollBehavior") != std::string::npos);
    EXPECT(commonJs.find("common.err.network") != std::string::npos);
    EXPECT(dashboardJs.find("aria-expanded") != std::string::npos);
    EXPECT(dashboardJs.find("pairreq.live.arrived") != std::string::npos);
    EXPECT(dashboardJs.find("preferredScrollBehavior") != std::string::npos);
    EXPECT(settingsJs.find("aria-invalid") != std::string::npos);
    EXPECT(logsJs.find("_logsInitialRendered") != std::string::npos);

    TEST("web tokens contract: zero inline HTML event handlers for strict CSP script-src 'self'");
    const std::regex inlineHandler("\\bon(?:click|change|input|error|load|submit|keydown)=");
    EXPECT(!std::regex_search(html, inlineHandler));

    TEST("web tokens contract: Windows High Contrast forced-colors, skip-link, copy target, print");
    const std::string forcedColorsBlock = cssBlock(css, "\n@media (forced-colors: active)");
    EXPECT(!forcedColorsBlock.empty());
    EXPECT(forcedColorsBlock.find(".icon-heart-mask") != std::string::npos);
    EXPECT(forcedColorsBlock.find("forced-color-adjust: none;") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".slider") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".slider::before") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".status-dot") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".slot-meter-fill") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".chart-seg-rx") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".chart-seg-tx") != std::string::npos);
    EXPECT(forcedColorsBlock.find(".shell-tab[aria-selected=\"true\"]") != std::string::npos);

    const std::string skipRule = cssBlock(css, "\n.skip-link");
    EXPECT(!skipRule.empty());
    EXPECT(skipRule.find("env(safe-area-inset-top)") != std::string::npos);
    EXPECT(skipRule.find("env(safe-area-inset-left)") != std::string::npos);
    EXPECT(!cssBlock(css, "\nbody.modal-open").empty());

    const std::string copyBtnRule = cssBlock(css, "\n.btn-copy");
    EXPECT(!copyBtnRule.empty());
    EXPECT(copyBtnRule.find("min-height: var(--dish-size-target-pointer);") != std::string::npos);

    const std::string coarseBlock = cssBlock(css, "\n@media (pointer: coarse)");
    EXPECT(coarseBlock.find(".btn-copy") != std::string::npos);
    EXPECT(coarseBlock.find(".skip-link") != std::string::npos);

    const std::string printBlock = cssBlock(css, "\n@media print");
    EXPECT(!printBlock.empty());
    EXPECT(printBlock.find(".app-shell-header") != std::string::npos);
    EXPECT(printBlock.find(".log-container") != std::string::npos);

    TEST("web tokens contract: new Best-in-Class OS i18n keys present in all 6 locales");
    constexpr std::array<const char*, 6> kLocales = {"en", "bs", "de", "es", "fr", "pt-BR"};
    for (const char* loc : kLocales) {
        const Json dict = Json::parse(readFileAll(webPath(std::string("lang/") + loc + ".json")));
        for (const char* key : {
                 "shell.skip-to-content",
                 "common.err.network",
                 "common.copy",
                 "common.copied",
                 "common.copy-failed",
                 "pin.copy.label",
                 "pin.copied",
                 "dashboard.host.lan-address",
                 "dashboard.host.copy-lan.label",
                 "dashboard.host.lan-copied",
                 "backend.guide.copy-cmd.label",
                 "backend.guide.cmd-copied",
                 "pairreq.live.arrived",
             }) {
            EXPECT(dict.contains(key) && dict.at(key).is_string() &&
                   !dict.at(key).get<std::string>().empty());
        }
        const std::string arrived = dict.at("pairreq.live.arrived").get<std::string>();
        EXPECT(arrived.find("%1$s") != std::string::npos);
        EXPECT(arrived.find("%2$s") != std::string::npos);
    }
}

int main() {
    return satellite::test::runMain("test_web_tokens_contract", [] {
        std::cout << "Running web tokens contract tests...\n\n";
        test_tokens_stylesheet_bundled_and_loaded_first();
        test_zero_google_fonts_and_zero_raw_color_literals();
        test_persistent_app_shell_and_support_dish();
        test_stale_support_claims_removed();
        test_controls_meter_and_themes_wired();
        test_settings_cards_and_scoped_ports();
        test_pairing_modals_and_driver_banner_contracts();
        test_d080_and_d081_responsive_layout_and_touch_contracts();
        test_translucent_tint_contrast_guardrails();
        test_all_six_locales_parity_and_support_copy();
        test_best_in_class_os_web_craft_contracts();
        test_crlf_line_endings_normalized_for_multiline_selectors();
    });
}
