// SPDX-License-Identifier: LGPL-3.0-or-later

// Definitions live in the per-platform globals.cpp.
#pragma once

#include "core/config_store.h"
#include "core/log_writer.h"
#include "core/seen_devices.h"
#include "core/tracked_mutex.h"
#include "core/types.h"
#include "net/net_compat.h"

#include "httplib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern std::unique_ptr<ConfigStore> g_configStore;

extern std::atomic<bool> g_appRunning;
extern std::atomic<bool> g_listening;
// The input port that is bound, which is not the settings' until the next start; 0: none.
extern std::atomic<uint16_t> g_listeningPort;

// True while the mDNS responder thread holds its multicast socket; false when
// bind/join failed or the thread exited. Surfaced read-only in the web UI.
extern std::atomic<bool> g_mdnsResponderActive;
extern std::atomic<bool> g_uiAccess;

// Telemetry counters (read by webserver SSE).
extern std::atomic<uint64_t> g_packetCount;
extern std::atomic<uint64_t> g_submitOk;
extern std::atomic<uint64_t> g_submitFail;
extern std::atomic<uint64_t> g_lastLoopUs;
extern std::atomic<uint64_t> g_maxLoopUs;
extern std::atomic<uint32_t> g_senderIP;
// The device ids and names the pairing and session routes have met this run,
// for the diagnostics scrubbers (core/seen_devices.h).
extern satellite::SeenDevices g_seenDevices;

extern std::atomic<uint64_t> g_decryptFail;
extern std::atomic<uint64_t> g_replayDrop;

extern std::string g_webDir;

satellite::LogWriter& logWriter();

void logMsg(LogLevel level, const std::string& source, const std::string& message);
