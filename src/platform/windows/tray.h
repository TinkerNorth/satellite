// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/tray_screen.h"
#include "globals.h"

#include <string>

class SessionService;
class UpdateService;

struct TrayServices {
    UpdateService& updates;
    SessionService& sessions;
    satellite::tray::TrayScreen& screen;
};

void addTrayIcon(HWND hwnd);
void removeTrayIcon();
void showTrayMenu(HWND hwnd);
void updateTrayTooltip();
void notifyPairRequestWindows(const std::string& deviceId);
void notifyUpdateAvailableWindows(const std::string& version);
void notifyScreenChangedWindows();
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
