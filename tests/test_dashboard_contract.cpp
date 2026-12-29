// SPDX-License-Identifier: LGPL-3.0-or-later

// What the dashboard reads of this change, held to where the server writes
// it: the Test button's lanes and caps against core/feedback_test.h and the
// wire cap names, and every string the new surfaces look up against all six
// locales, including the names the server sends (lastGameOutput kinds, check
// results, database sources).
#include "../src/core/config_patch.h"
#include "../src/core/controller_db_service.h"
#include "../src/core/descriptor_json.h"
#include "../src/core/diagnostics_bundle.h"
#include "../src/core/feedback_test.h"
#include "../src/core/json.h"
#include "../src/core/screen/check_step.h"
#include "../src/core/screen/display_strategy_policy.h"
#include "../src/core/screen/media_reasons.h"
#include "../src/core/types.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

#include "test_util.h"

using namespace satellite;

namespace {

const char* const LOCALES[] = {"en", "bs", "de", "es", "fr", "pt-BR"};

std::string readFileAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    return {(std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()};
}

std::string web(const std::string& relative) {
    return readFileAll(std::string(WEB_DIR) + "/" + relative);
}

Json locale(const std::string& name) {
    Json j;
    jsonParse(web("lang/" + name + ".json"), j);
    return j;
}

std::string capName(uint16_t bit) {
    for (const CapName& c : CAP_NAMES) {
        if (c.bit == bit) return c.name;
    }
    return "";
}

struct LanePair {
    std::string lane;
    std::string cap;
};

std::vector<LanePair> dashboardLanes() {
    std::vector<LanePair> out;
    const std::string js = web("js/state/dashboard_model.js");
    const std::regex table("(?:export )?const TEST_LANES = \\[([\\s\\S]*?)\\];");
    std::smatch m;
    if (!std::regex_search(js, m, table)) return out;
    const std::string body = m[1].str();
    const std::regex row("\\{ lane: '([A-Za-z]+)', cap: '([A-Za-z]+)' \\}");
    for (std::sregex_iterator it(body.begin(), body.end(), row), end; it != end; ++it) {
        out.push_back({(*it)[1].str(), (*it)[2].str()});
    }
    return out;
}

std::vector<std::string> allWebJsSources() {
    std::vector<std::string> out;
    const std::filesystem::path root(WEB_DIR);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".js") continue;
        out.push_back(readFileAll(entry.path().string()));
    }
    return out;
}

// Every t('key') a script names whole; a key built from a server value
// (t('prefix.' + name)) is held to the server's names above instead.
std::vector<std::string> literalKeys(const std::string& js) {
    std::vector<std::string> keys;
    const std::regex call("\\bt\\('([a-z0-9.-]+)'\\s*[,)]");
    for (std::sregex_iterator it(js.begin(), js.end(), call), end; it != end; ++it) {
        keys.push_back((*it)[1].str());
    }
    return keys;
}

void expectInEveryLocale(const std::string& key) {
    for (const char* name : LOCALES) {
        const Json j = locale(name);
        const bool present =
            j.contains(key) && j[key].is_string() && !j[key].get<std::string>().empty();
        if (!present) std::cerr << "  missing " << key << " in " << name << "\n";
        EXPECT(present);
    }
}

std::vector<std::string> quotedList(const std::string& body) {
    std::vector<std::string> out;
    const std::regex item("'([A-Za-z]+)'");
    for (std::sregex_iterator it(body.begin(), body.end(), item), end; it != end; ++it) {
        out.push_back((*it)[1].str());
    }
    return out;
}

std::vector<std::string> dashboardReportCategories() {
    const std::string js = web("js/state/diagnostics_model.js");
    const std::regex table("(?:export )?const REPORT_CATEGORIES = \\[([^\\]]*)\\];");
    std::smatch m;
    if (!std::regex_search(js, m, table)) return {};
    return quotedList(m[1].str());
}

std::vector<std::string> formReportCategories() {
    std::vector<std::string> out;
    const std::string html = web("index.html");
    const size_t select = html.find("<select id=\"debug-report-category\"");
    const size_t close = html.find("</select>", select);
    if (select == std::string::npos || close == std::string::npos) return out;
    const std::string body = html.substr(select, close - select);
    const std::regex option("<option value=\"([A-Za-z]+)\"");
    for (std::sregex_iterator it(body.begin(), body.end(), option), end; it != end; ++it) {
        out.push_back((*it)[1].str());
    }
    return out;
}

std::vector<std::string> coreReportCategories() {
    std::vector<std::string> out;
    for (const char* name : REPORT_CATEGORIES) out.push_back(name);
    return out;
}

} // namespace

static void test_report_categories_match_the_contract() {
    TEST("the report's categories are the contract's six, in order, in the script and the form");
    const std::vector<std::string> core = coreReportCategories();
    EXPECT_EQ(core.size(), size_t{6});
    EXPECT(dashboardReportCategories() == core);
    EXPECT(formReportCategories() == core);

    TEST("every report category has its label in all six locales");
    for (const std::string& name : core) expectInEveryLocale("report.category." + name);
    expectInEveryLocale("debug.report.text-placeholder");

    TEST("the support subject keeps its English prefix in every locale, so support can filter on "
         "it");
    for (const char* name : LOCALES) {
        const Json j = locale(name);
        const std::string subject = jsonStr(j, "mail.support-subject");
        EXPECT(subject.rfind("Dish support: %1$s · Satellite %2$s ", 0) == 0);
        EXPECT(subject.find("%3$s") != std::string::npos);
    }

    TEST("the file carries the report as category, text and a null controller, and the mail "
         "starts with the person's words");
    const std::string viewJs = web("js/views/diagnostics_view.js");
    const std::string modelJs = web("js/state/diagnostics_model.js");
    EXPECT(viewJs.find(
               "return { category, text: text ? text.value.trim() : '', controller: null };") !=
           std::string::npos);
    EXPECT(modelJs.find("const words = report.text ? [report.text, ''] : [];") !=
           std::string::npos);
    EXPECT(modelJs.find("t('mail.support-subject',") != std::string::npos);
}

static void test_test_lanes_match_the_server() {
    TEST("the dashboard's TEST_LANES are FEEDBACK_LANES, in order, each with its wire cap name");
    const std::vector<LanePair> lanes = dashboardLanes();
    const size_t expected = sizeof(FEEDBACK_LANES) / sizeof(FEEDBACK_LANES[0]);
    EXPECT_EQ(lanes.size(), expected);
    for (size_t i = 0; i < lanes.size() && i < expected; i++) {
        EXPECT_EQ(lanes[i].lane, std::string(FEEDBACK_LANES[i].name));
        EXPECT_EQ(lanes[i].cap, capName(FEEDBACK_LANES[i].cap));
    }
}

static void test_server_names_have_strings() {
    TEST("every lane and every lastGameOutput kind has its label in all six locales");
    for (const FeedbackLaneInfo& lane : FEEDBACK_LANES) {
        expectInEveryLocale(std::string("controllers.lane.") + lane.name);
    }
    for (const GameOutputName& kind : GAME_OUTPUT_NAMES) {
        if (kind.kind != GameOutputKind::None) {
            expectInEveryLocale(std::string("controllers.lane.") + kind.name);
        }
    }

    TEST("every check result and database source has its label in all six locales");
    const DbCheckResult results[] = {DbCheckResult::UpToDate, DbCheckResult::Updated,
                                     DbCheckResult::Offline, DbCheckResult::Invalid,
                                     DbCheckResult::Off};
    for (const DbCheckResult r : results) {
        expectInEveryLocale(std::string("settings.controller-db.result.") + dbCheckResultName(r));
    }
    expectInEveryLocale(std::string("settings.controller-db.source.") +
                        dbSourceName(DbSource::Bundled));
    expectInEveryLocale(std::string("settings.controller-db.source.") +
                        dbSourceName(DbSource::Cache));
}

static void test_new_surfaces_are_translated() {
    TEST("every literal t('...') key across all web ES modules is in all six locales");
    const std::string settings = web("js/views/settings_view.js");
    const size_t dbBlock = settings.find("// The controller database block");
    EXPECT(dbBlock != std::string::npos);
    std::vector<std::string> keys;
    for (const std::string& src : allWebJsSources()) {
        const std::vector<std::string> more = literalKeys(src);
        keys.insert(keys.end(), more.begin(), more.end());
    }
    EXPECT(keys.size() > 100);
    for (const std::string& key : keys) expectInEveryLocale(key);
    const std::string html = web("index.html");
    const std::regex attr(
        "data-i18n=\"((?:settings\\.controller-db|debug\\.report|report\\.category)[A-Za-z.-]*)\"");
    for (std::sregex_iterator it(html.begin(), html.end(), attr), end; it != end; ++it) {
        expectInEveryLocale((*it)[1].str());
    }
}

// The names of an enum's values, which stand from 1 without a gap: up to the first number
// that has none, so a value added later is held to its words too.
template <typename Code, typename Name> static std::vector<std::string> namesOf(Name name) {
    std::vector<std::string> out;
    for (uint8_t code = 1; *name(static_cast<Code>(code)) != '\0'; code++) {
        out.emplace_back(name(static_cast<Code>(code)));
    }
    return out;
}

static void test_the_screens_codes_have_words() {
    using namespace satellite::screen;
    TEST("every reason the screen or the sound cannot be had has its words in all six locales");
    const auto screen =
        namesOf<PictureReason>([](PictureReason reason) { return reasonName(reason); });
    const auto sound = namesOf<SoundReason>([](SoundReason reason) { return reasonName(reason); });
    EXPECT_EQ(screen.size(), size_t{5});
    EXPECT_EQ(sound.size(), size_t{4});
    for (const std::string& code : screen) {
        expectInEveryLocale("settings.screen.reason.screen." + code);
    }
    expectInEveryLocale("settings.screen.reason.screen.notPermitted.wayland");
    expectInEveryLocale("settings.screen.choose-screen");
    expectInEveryLocale("settings.screen.software-note");
    expectInEveryLocale("settings.screen.software-note.fedora-mesa");
    expectInEveryLocale("settings.screen.figure.encode-software");
    for (const std::string& code : sound) {
        expectInEveryLocale("settings.screen.reason.sound." + code);
    }

    TEST("Satellite's own two reasons are the page's two, with one sentence for both lines");
    const std::string own = std::string("['") + PORT_IN_USE + "', '" + NOT_RESPONDING + "']";
    EXPECT(web("js/state/screen_model.js").find("const SCREEN_LANE_REASONS = " + own + ";") !=
           std::string::npos);
    for (const char* code : {PORT_IN_USE, NOT_RESPONDING}) {
        expectInEveryLocale(std::string("settings.screen.reason.") + code);
    }

    TEST("every step of the check that can fail has its words in all six locales");
    const auto steps = namesOf<CheckStep>(checkStepName);
    EXPECT_EQ(steps.size(), size_t{4});
    for (const std::string& step : steps) expectInEveryLocale("settings.screen.failed." + step);

    TEST("every way a port is refused has its words in all six locales");
    for (const PortRefusal refusal : {PortRefusal::OwnPort, PortRefusal::OtherProgram}) {
        expectInEveryLocale(std::string("settings.port.refused.") + refusalName(refusal));
    }
    EXPECT(web("js/state/settings_model.js")
               .find(std::string("reason === '") + refusalName(PortRefusal::OutOfRange) + "'") !=
           std::string::npos);
}

static void test_the_screens_surfaces_are_translated() {
    TEST("every string the screen's card, its section and its ports name is in all six locales");
    std::vector<std::string> keys =
        literalKeys(web("js/state/screen_model.js") + "\n" + web("js/views/screen_view.js") + "\n" +
                    web("js/views/screen_settings_view.js"));
    EXPECT(keys.size() >= 12);
    for (const char* state : {"ready", "unsupported", "unavailable"}) {
        keys.push_back(std::string("settings.screen.state.") + state);
    }
    for (const char* found : {"found", "not-found"}) {
        keys.push_back(std::string("settings.screen.app.") + found);
    }
    for (const char* what : {"screen", "sound"}) {
        for (const char* prefix : {"settings.screen.line.", "settings.screen-port.stops-",
                                   "devices.disconnect.stops-"}) {
            keys.push_back(std::string(prefix) + what);
        }
    }
    const std::string html = web("index.html");
    const std::regex attr(
        "data-i18n=\"((?:settings\\.(?:screen|port)|dashboard\\.screen|modal\\.leave)[a-z0-9.-]*)"
        "\"");
    for (std::sregex_iterator it(html.begin(), html.end(), attr), end; it != end; ++it) {
        keys.push_back((*it)[1].str());
    }
    for (const std::string& key : keys) expectInEveryLocale(key);

    TEST("the words that send the owner to a card call it what its heading does, in each language");
    for (const char* name : LOCALES) {
        const Json words = locale(name);
        const std::string card = jsonStr(words, "settings.network-startup.title");
        const std::string reason = jsonStr(words, "settings.screen.reason.portInUse");
        EXPECT_TELLING(!card.empty() && reason.find(card) != std::string::npos,
                       name << " says: " << reason << " and the card is " << card);
    }
}

static void test_check_now_follows_the_switch() {
    TEST("Settings disables Check now while the automatic check is off, and while one runs");
    const std::string js = web("js/views/settings_view.js");
    EXPECT(js.find("check.disabled = s.enabled !== true || s.checking === true;") !=
           std::string::npos);
    const std::string html = web("index.html");
    EXPECT(html.find("id=\"settings-btnCdbCheck\"") != std::string::npos);
    EXPECT(html.find("id=\"settings-controllerDbUpdates\"") != std::string::npos);
}

static void test_d95_strategies_telemetry_and_rollback_contract() {
    using namespace satellite::screen;
    TEST("D-95: every strategy, HDR, refresh, blanking, telemetry and tray key is in all 6 "
         "locales");
    for (const char* key : {
             "settings.screen.display-strategy.label",
             "settings.screen.display-strategy.auto",
             "settings.screen.display-strategy.virtual-driver",
             "settings.screen.display-strategy.virtual-capture",
             "settings.screen.display-strategy.physical",
             "settings.screen.display-strategy.active",
             "settings.screen.display-strategy.reason.not-installed",
             "settings.screen.display-strategy.reason.os-too-old",
             "settings.screen.display-strategy.reason.driver-error",
             "settings.screen.display-strategy.reason.not-on-system",
             "settings.screen.physical-monitor.label",
             "settings.screen.physical-monitor.primary",
             "settings.screen.match-client.label",
             "settings.screen.match-client.hint",
             "settings.screen.refresh-multiplier.label",
             "settings.screen.refresh-multiplier.1x",
             "settings.screen.refresh-multiplier.2x",
             "settings.screen.refresh-multiplier.4x",
             "settings.screen.refresh-multiplier.max",
             "settings.screen.blank-physical.label",
             "settings.screen.blank-physical.hint",
             "settings.screen.blank-physical.confirm-body",
             "settings.screen.blank-physical.confirm-keep",
             "settings.screen.blank-physical.confirm-restore",
             "settings.screen.blank-physical.macos-note",
             "settings.screen.hdr.label",
             "settings.screen.hdr.auto",
             "settings.screen.hdr.sdr",
             "settings.screen.hdr.hdr10",
             "settings.screen.hdr.ready",
             "settings.screen.hdr.unavailable",
             "settings.screen.sound-strategy.label",
             "settings.screen.sound-strategy.auto",
             "settings.screen.sound-strategy.virtual",
             "settings.screen.sound-strategy.shared",
             "settings.screen.sound-strategy.mute-guard-note",
             "dashboard.screen.restore-displays",
             "dashboard.screen.displays-restored",
             "dashboard.screen.stage.capture",
             "dashboard.screen.stage.encode",
             "dashboard.screen.stage.queue",
             "dashboard.screen.stage.network",
             "dashboard.screen.stage.decode",
             "dashboard.screen.stage.total",
             "tray.restore-displays",
             "client.detail.host-pipeline",
             "client.detail.virtual-display",
             "client.detail.physical-monitor",
             "client.detail.virtual-sound",
             "client.detail.shared-speakers",
             "client.detail.software-encoding",
             "client.detail.software-encoding-note",
         }) {
        expectInEveryLocale(key);
    }

    TEST("D-95: all 7 host settings, 15s rollback modal, restore action, and per-stage telemetry "
         "are wired across index.html, screen_view.js, and settings_view.js");
    const std::string html = web("index.html");
    const std::string screenJs =
        web("js/views/screen_view.js") + "\n" + web("js/views/screen_settings_view.js");
    const std::string settingsJs = web("js/views/settings_view.js");
    for (const char* id : {
             "id=\"settings-screenDisplayStrategy\"",
             "id=\"settings-screenPhysicalDisplayId\"",
             "id=\"settings-screenMatchClientMode\"",
             "id=\"settings-screenRefreshMultiplier\"",
             "id=\"settings-screenBlankPhysicalMonitors\"",
             "id=\"settings-screenHdrMode\"",
             "id=\"settings-screenSoundStrategy\"",
             "id=\"settings-screen-blank-confirm\"",
             "id=\"settings-btnRestoreDisplays\"",
             "id=\"blank-confirm-modal\"",
             "id=\"blank-confirm-restore\"",
             "id=\"blank-confirm-keep\"",
             "id=\"screen-restore-displays\"",
             "id=\"screen-pipeline\"",
             "id=\"screen-telemetry\"",
         }) {
        EXPECT_TELLING(html.find(id) != std::string::npos, "missing in index.html: " << id);
    }
    for (const DisplayStrategy st :
         {DisplayStrategy::Auto, DisplayStrategy::VirtualDriverEncode,
          DisplayStrategy::VirtualCapture, DisplayStrategy::PhysicalMirror}) {
        const std::string val = std::string("value=\"") + displayStrategyName(st) + "\"";
        EXPECT_TELLING(html.find(val) != std::string::npos, "missing display strategy: " << val);
    }
    for (const RefreshMultiplier m : {RefreshMultiplier::X1, RefreshMultiplier::X2,
                                      RefreshMultiplier::X4, RefreshMultiplier::Max}) {
        const std::string val = std::string("value=\"") + refreshMultiplierName(m) + "\"";
        EXPECT_TELLING(html.find(val) != std::string::npos, "missing refresh multiplier: " << val);
    }
    for (const HdrMode h : {HdrMode::Auto, HdrMode::Sdr, HdrMode::Hdr10}) {
        const std::string val = std::string("value=\"") + hdrModeName(h) + "\"";
        EXPECT_TELLING(html.find(val) != std::string::npos, "missing HDR mode: " << val);
    }
    for (const SoundStrategy ss :
         {SoundStrategy::Auto, SoundStrategy::VirtualSink, SoundStrategy::LoopbackShared}) {
        const std::string val = std::string("value=\"") + soundStrategyName(ss) + "\"";
        EXPECT_TELLING(html.find(val) != std::string::npos, "missing sound strategy: " << val);
    }
    EXPECT(screenJs.find("/api/screen/confirm-blank-monitors") != std::string::npos);
    EXPECT(screenJs.find("/api/screen/restore-displays") != std::string::npos);
    EXPECT(screenJs.find("/api/server/capabilities") != std::string::npos);
    EXPECT(settingsJs.find("screenDisplayStrategy") != std::string::npos);
    EXPECT(settingsJs.find("screenBlankPhysicalMonitors") != std::string::npos);
    EXPECT(settingsJs.find("screenSoundStrategy") != std::string::npos);
}

static void test_driver_upgrade_ux_contract() {
    TEST("driver upgrade UX: every drivers.* key referenced in dashboard_model.js / "
         "driver_banner_view.js exists in all 6 locales");
    const std::string modelJs = web("js/state/dashboard_model.js");
    const std::string viewJs = web("js/views/driver_banner_view.js");
    const std::string js = modelJs + "\n" + viewJs;
    std::vector<std::string> driverKeys;
    for (const std::string& key : literalKeys(js)) {
        if (key.rfind("drivers.", 0) == 0) driverKeys.push_back(key);
    }
    EXPECT(driverKeys.size() >= 25);
    for (const std::string& key : driverKeys) expectInEveryLocale(key);

    TEST("driver upgrade UX: drivers.detail.restart is genericized with %1$s and never hardcodes "
         "ViGEmBus");
    for (const char* name : LOCALES) {
        const Json words = locale(name);
        const std::string restart = jsonStr(words, "drivers.detail.restart");
        EXPECT_TELLING(restart.find("%1$s") != std::string::npos,
                       name << " drivers.detail.restart missing %1$s: " << restart);
        EXPECT_TELLING(restart.find("ViGEmBus") == std::string::npos,
                       name << " drivers.detail.restart still hardcodes ViGEmBus: " << restart);
    }

    TEST("driver upgrade UX: driverBannerActions keeps the in-place retry CTA on install error "
         "and enforces single primary CTA");
    const size_t actionsPos = modelJs.find("function driverBannerActions(");
    const size_t installPos = modelJs.find("function driverInstallAction(");
    EXPECT(actionsPos != std::string::npos && installPos != std::string::npos);
    if (actionsPos != std::string::npos && installPos != std::string::npos) {
        const std::string actionsBody = modelJs.substr(actionsPos, installPos - actionsPos);
        const size_t hmInstPos = actionsBody.find("const hmInstallable =");
        const size_t hmInstEnd = actionsBody.find(';', hmInstPos);
        EXPECT(hmInstPos != std::string::npos && hmInstEnd != std::string::npos);
        if (hmInstPos != std::string::npos && hmInstEnd != std::string::npos) {
            const std::string hmInstallableExpr =
                actionsBody.substr(hmInstPos, hmInstEnd - hmInstPos);
            EXPECT(hmInstallableExpr.find("driverInstallError") == std::string::npos);
        }
        EXPECT(actionsBody.find("driverInstallAction(hmIsUpdate") != std::string::npos);
        EXPECT(actionsBody.find("driverRepairAction(!hasPrimary") != std::string::npos);
    }
    EXPECT(modelJs.find("t('drivers.btn.retry')") != std::string::npos);
    EXPECT(viewJs.find("d.driverInstallInFlight") != std::string::npos);
    EXPECT(viewJs.find("showToast(msg, 'ok')") != std::string::npos);
}

int main() {
    return satellite::test::runMain("dashboard_contract", [] {
        test_check_now_follows_the_switch();
        test_test_lanes_match_the_server();
        test_server_names_have_strings();
        test_the_screens_codes_have_words();
        test_the_screens_surfaces_are_translated();
        test_d95_strategies_telemetry_and_rollback_contract();
        test_driver_upgrade_ux_contract();
        test_new_surfaces_are_translated();
        test_report_categories_match_the_contract();
    });
}
