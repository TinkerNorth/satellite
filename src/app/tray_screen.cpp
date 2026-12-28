// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/tray_screen.h"

#include "app/screen_service.h"
#include "core/catalog.h"

#include <fstream>
#include <iterator>
#include <utility>

namespace satellite::tray {

namespace {

ShownPlace placeOf(const screen::ScreenOverview::Spot& spot) {
    switch (spot.on) {
    case screen::Place::Kind::None:
        break;
    case screen::Place::Kind::Device:
        return {"device/" + spot.deviceId, spot.name};
    case screen::Place::Kind::Cast:
        return {"tv/" + spot.name, spot.name}; // deviceId is its sender's
    }
    return {};
}

} // namespace

TrayScreen::TrayScreen(screen::ScreenService& screen, ScreenWords words)
    : screen_(screen), words_(std::move(words)) {}

std::vector<ScreenNotice> TrayScreen::refresh() {
    const screen::ScreenOverview now = screen_.overview();
    switchWorks_ = now.support.screenSupported;
    switchOn_ = switchWorks_ && now.allowed;
    physicalMonitorsBlanked_ = now.physicalMonitorsBlanked;
    canRestoreDisplays_ = now.physicalMonitorsBlanked || now.blankConfirmPending ||
                          (now.blankPhysicalSupported && now.blankPhysicalEnabled);
    activeStreamCount_ =
        now.multiStream.streams.empty() ? now.viewers.size() : now.multiStream.streams.size();
    castActive_ = now.cast.has_value();
    castTargets_.clear();
    for (const screen::CastDevice& dev : now.castDevices.found) {
        if (dev.capabilityTier == "audio-only") continue;
        castTargets_.push_back(
            CastTargetItem{dev.target, dev.name, dev.nativeDish && dev.nativeDish->online});
    }
    const ScreenSign before =
        std::exchange(sign_, signOf(placeOf(now.picture), placeOf(now.sound)));
    return noticesSince(before, sign_, words_);
}

std::vector<std::string> TrayScreen::rows() const { return signRows(sign_, words_); }

std::vector<std::string> TrayScreen::tooltipRows() const {
    return satellite::tray::tooltipRows(sign_, words_);
}

std::string TrayScreen::restoreDisplaysItem() const {
    return satellite::tray::restoreDisplaysItem(canRestoreDisplays_, words_);
}

std::string TrayScreen::stopItem() const { return satellite::tray::stopItem(sign_, words_); }

void TrayScreen::restorePhysicalDisplays() {
    // P1-4: fire-and-forget onto ScreenWorker so ThreadRole::Gui never blocks on CCD.
    screen_.restorePhysicalDisplaysAsync();
    screen_.settingsChanged();
}

void TrayScreen::startCastToTarget(const std::string& targetId) {
    (void)screen_.startCastAdmin(targetId, true, cast::StreamOverlayMode::Intro);
}

void TrayScreen::toggleCastOverlay() {
    castOverlayPinned_ = !castOverlayPinned_;
    (void)screen_.setCastOverlay(castOverlayPinned_ ? cast::StreamOverlayMode::Pinned
                                                    : cast::StreamOverlayMode::Off);
}

void TrayScreen::stopEverything() { screen_.stopShowing(); }

ScreenWords loadScreenWords(const std::string& webDir, const std::vector<std::string>& languages,
                            MenuCase menus) {
    const std::string locale = resolveCatalogLocale(languageList(languages));
    std::ifstream file(webDir + "/lang/" + locale + ".json", std::ios::binary);
    const std::string strings{std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>()};
    return screenWordsIn(locale, strings, menus);
}

} // namespace satellite::tray
