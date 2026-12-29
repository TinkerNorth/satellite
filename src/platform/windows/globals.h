// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

// Keep first: <winsock2.h> must precede <windows.h>, and both must precede
// <shellapi.h> / <setupapi.h> / <shlobj.h>.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "app/app_state.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <atomic>
#include <thread>
#include <mutex>
#include <fstream>
#include <vector>
#include <map>
#include <unordered_map>
#include <random>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <array>
#include <functional>

#include <shellapi.h>
#include <setupapi.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <bcrypt.h>

#include "ViGEm/BusShared.h"

inline const UINT WM_TRAYICON = WM_APP + 1;
inline const UINT IDM_OPEN_UI = 1001;
inline const UINT IDM_EXIT = 1003;
inline const UINT IDM_CHECK_UPDATES = 1004;
inline const UINT IDM_INSTALL_UPDATE = 1005;
inline const UINT IDM_OPEN_LOGS = 1006;
inline const UINT IDM_REPORT_PROBLEM = 1007;
inline const UINT IDM_DONATE = 1008;
inline const UINT IDM_ALLOW_MOUSE_CONTROL = 1009;
inline const UINT IDM_AUTO_START = 1010;
inline const UINT IDM_ALLOW_SCREEN = 1011;
inline const UINT IDM_STOP_SCREEN = 1012;
inline const UINT IDM_RESTORE_DISPLAYS = 1013;
inline const UINT IDM_TOGGLE_CAST_OVERLAY = 1014;
// Dynamic per-request review-pairing items occupy [BASE, BASE + N); their order
// maps to the deviceId vector snapshotted from pendingPairRequests().
inline const UINT IDM_PAIR_REVIEW_BASE = 1100;
inline const UINT IDM_CAST_TARGET_BASE = 1200;

extern HWND g_hwnd;
