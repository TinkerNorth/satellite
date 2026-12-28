// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_settings.h"

#include "app/app_state.h"

#include <random>

bool screenAllowedFromConfig() { return g_configStore ? g_configStore->allowScreen() : false; }

uint16_t screenPortFromConfig() {
    return g_configStore ? g_configStore->screenPort() : static_cast<uint16_t>(DEFAULT_SCREEN_PORT);
}

satellite::screen::DisplayStrategy screenDisplayStrategyFromConfig() {
    return g_configStore ? g_configStore->screenDisplayStrategy()
                         : satellite::screen::DisplayStrategy::Auto;
}

bool screenMatchClientModeFromConfig() {
    return g_configStore ? g_configStore->screenMatchClientMode() : true;
}

satellite::screen::RefreshMultiplier screenRefreshMultiplierFromConfig() {
    return g_configStore ? g_configStore->screenRefreshMultiplier()
                         : satellite::screen::RefreshMultiplier::X2;
}

bool screenBlankPhysicalMonitorsFromConfig() {
    return g_configStore ? g_configStore->screenBlankPhysicalMonitors() : false;
}

satellite::screen::HdrMode screenHdrModeFromConfig() {
    return g_configStore ? g_configStore->screenHdrMode() : satellite::screen::HdrMode::Auto;
}

std::string screenPhysicalDisplayIdFromConfig() {
    return g_configStore ? g_configStore->current()->screenPhysicalDisplayId : std::string();
}

satellite::screen::SoundStrategy screenSoundStrategyFromConfig() {
    return g_configStore ? g_configStore->screenSoundStrategy()
                         : satellite::screen::SoundStrategy::Auto;
}

satellite::screen::OnGameExit screenOnGameExitFromConfig() {
    return g_configStore ? satellite::screen::parseOnGameExit(g_configStore->current()->onGameExit)
                         : satellite::screen::OnGameExit::Desktop;
}

satellite::screen::SessionModeKind screenSessionModeFromConfig() {
    return g_configStore
               ? satellite::screen::parseSessionModeKind(g_configStore->current()->sessionMode)
               : satellite::screen::SessionModeKind::Auto;
}

bool discoverLocalGamesFromConfig() {
    return g_configStore ? g_configStore->discoverLocalGames() : true;
}

satellite::screen::ScreenSettings screenSettingsFromConfig() {
    satellite::screen::ScreenSettings settings;
    settings.allowed = screenAllowedFromConfig;
    settings.port = screenPortFromConfig;
    settings.displayStrategy = screenDisplayStrategyFromConfig;
    settings.matchClientMode = screenMatchClientModeFromConfig;
    settings.refreshMultiplier = screenRefreshMultiplierFromConfig;
    settings.blankPhysicalMonitors = screenBlankPhysicalMonitorsFromConfig;
    settings.hdrMode = screenHdrModeFromConfig;
    settings.physicalDisplayId = screenPhysicalDisplayIdFromConfig;
    settings.soundStrategy = screenSoundStrategyFromConfig;
    settings.onGameExit = screenOnGameExitFromConfig;
    settings.sessionMode = screenSessionModeFromConfig;
    settings.discoverLocalGames = discoverLocalGamesFromConfig;
    settings.pairedDevices = [] {
        if (!g_configStore) return std::vector<PairedDevice>{};
        return g_configStore->current()->pairedDevices;
    };
    settings.onBlankMonitorsRolledBack = [] {
        if (!g_configStore) return;
        g_configStore->update([](Config& cfg) {
            if (!cfg.screenBlankPhysicalMonitors) return false;
            cfg.screenBlankPhysicalMonitors = false;
            return true;
        });
    };
    return settings;
}

uint32_t screenEpochStart() { return std::random_device{}(); }
