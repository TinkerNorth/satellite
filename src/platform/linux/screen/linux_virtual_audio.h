// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux PipeWire 5 ms virtual audio null sink (`support.null-audio-sink`,
// `node.force-quantum=240`, `object.linger=false` so PipeWire automatically
// destroys the sink if Satellite exits or crashes) with atomic
// `audio_state_journal.json` default-sink restore on stop or crash recovery.
// Zero hard link-time dependencies (runtime dlopen libpipewire-0.3 / libpulse).
#pragma once

#include "core/screen/display_topology_journal.h"
#include "core/screen/linux_vdisplay_policy.h"
#include "net/journal_file.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace satellite::screen::linuxos {

inline constexpr const char* LINUX_VIRTUAL_SINK_NAME = "satellite-screen-sink";
inline constexpr const char* LINUX_VIRTUAL_SINK_DESC = "Satellite Virtual Audio";

// Pure PipeWire property specification for the 5 ms self-clocking null sink
// (unit-tested without a live PipeWire daemon).
std::vector<std::pair<std::string, std::string>> buildPipeWireNullSinkProperties();

// Returns `~/.local/state/satellite/audio_state_journal.json` (resolved from passwd,
// with `/tmp/satellite/` fallback).
std::string defaultLinuxAudioJournalPath();

class LinuxVirtualAudioSink {
  public:
    explicit LinuxVirtualAudioSink(std::string journalPathOverride = {});
    ~LinuxVirtualAudioSink();
    LinuxVirtualAudioSink(const LinuxVirtualAudioSink&) = delete;
    LinuxVirtualAudioSink& operator=(const LinuxVirtualAudioSink&) = delete;

    // Replays any dirty audio_state_journal.json from a previous crash, restoring
    // the user's prior default sink before creating or probing a new virtual sink.
    // False while it cannot be read, too: activate() tries that again, and fails.
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail);

    // Creates the in-process PipeWire 5 ms null sink (`object.linger=false`),
    // writes an fsync'd audio_state_journal.json, and routes the default sink to it.
    // Nothing is routed that the journal cannot hold: it would stay so after a crash.
    bool activate(std::string& errorDetail);

    // Restores the prior default sink, destroys the PipeWire null sink node, and
    // clears `dirty = false` in the journal. Safe to call repeatedly.
    void deactivate() noexcept;

    bool active() const noexcept;
    std::string sinkName() const { return LINUX_VIRTUAL_SINK_NAME; }

  private:
    JournalFile<AudioStateJournal> journalFile_;
    bool isRecovered_ = false; // what an earlier run had left is known, and put back
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
