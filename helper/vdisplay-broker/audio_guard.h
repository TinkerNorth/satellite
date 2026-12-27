// SPDX-License-Identifier: LGPL-3.0-or-later

// Broker-side audio default-endpoint & mute recovery guard with atomic
// audio_state_journal.json persistence and PID-death / crash replay.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/screen/display_topology_journal.h"

#include <cstdint>
#include <string>

namespace satellite::vdisplay {

class BrokerAudioGuard {
  public:
    BrokerAudioGuard() noexcept = default;
    ~BrokerAudioGuard() = default;
    BrokerAudioGuard(const BrokerAudioGuard&) = delete;
    BrokerAudioGuard& operator=(const BrokerAudioGuard&) = delete;

    bool recoverDirtyJournalOnStartup(std::string& outError);

    // Journals current default playback endpoint / mute state before switching
    // to a virtual audio sink or applying verified-loopback speaker mute.
    bool switchToVirtualSink(uint64_t ownerPid, const std::string& targetDeviceId,
                             bool mutePhysicalSpeakers, std::string& outError, int64_t& outCode);

    // Restores the saved default playback endpoint and unmutes physical speakers.
    bool restoreAudio(std::string& outError, int64_t& outCode);

  private:
    static std::wstring journalFilePath();
    static std::string currentBootId();
    static bool isPidAlive(uint64_t pid) noexcept;
    static bool atomicWriteFile(const std::wstring& path, const std::string& data);
    static bool readFileToString(const std::wstring& path, std::string& outData);
    static bool replayAudioJournal(const satellite::screen::AudioStateJournal& journal,
                                   std::string& outError, int64_t& outCode);

    bool active_ = false;
    satellite::screen::AudioStateJournal savedJournal_{};
};

} // namespace satellite::vdisplay

#endif
