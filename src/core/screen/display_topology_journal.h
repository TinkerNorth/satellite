// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure crash-safe topology and audio state journals (Layer 2 zero-lockout
// recovery stack). Serializes/parses JSON for display_topology_journal.json
// and audio_state_journal.json and decides whether a dirty journal must be
// replayed on startup/reboot. Actual atomic file write + fsync + rename lives
// in platform adapters.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

inline constexpr int TOPOLOGY_JOURNAL_VERSION = 1;

struct JournalDisplayOutput {
    std::string id;
    std::string name;
    bool enabled = true;
    bool primary = false;
    bool isVirtual = false;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 60U;
    int32_t posX = 0;
    int32_t posY = 0;
    uint32_t scaleMilli = 1000U;
    uint32_t rotation = 0U;
    // Windows PnP device instance ID when disabled via CM_Disable_DevNode.
    std::string devnodeInstanceId;
    bool operator==(const JournalDisplayOutput&) const = default;
};

struct DisplayTopologyJournal {
    int version = TOPOLOGY_JOURNAL_VERSION;
    bool dirty = false;
    uint64_t ownerPid = 0ULL;
    std::string bootId;
    int64_t startedAtMs = 0;
    std::string platform; // "windows" | "linux"
    std::vector<JournalDisplayOutput> outputs;
    // Opaque hex/base64 serialized Windows DISPLAYCONFIG_PATH_INFO / MODE_INFO arrays.
    std::string rawWindowsPaths;
    std::string rawWindowsModes;
    std::vector<std::string> disabledDevnodeIds;
    bool operator==(const DisplayTopologyJournal&) const = default;
};

struct AudioStateJournal {
    int version = TOPOLOGY_JOURNAL_VERSION;
    bool dirty = false;
    uint64_t ownerPid = 0ULL;
    std::string bootId;
    int64_t startedAtMs = 0;
    std::string platform; // "windows" | "linux" | "macos"
    std::string previousDefaultDeviceId;
    std::string previousDefaultDeviceName;
    bool wasMuted = false;
    bool muteAppliedBySatellite = false;
    std::string virtualSinkName;
    bool operator==(const AudioStateJournal&) const = default;
};

std::string serializeDisplayTopologyJournal(const DisplayTopologyJournal& journal);
std::optional<DisplayTopologyJournal> parseDisplayTopologyJournal(std::string_view text);

std::string serializeAudioStateJournal(const AudioStateJournal& journal);
std::optional<AudioStateJournal> parseAudioStateJournal(std::string_view text);

// True iff the journal is marked dirty AND belongs to a dead process, another
// PID, or a previous OS boot, meaning startup must replay the saved state.
bool shouldReplayDisplayJournal(const DisplayTopologyJournal& journal, uint64_t currentPid,
                                bool ownerPidAlive, std::string_view currentBootId) noexcept;

bool shouldReplayAudioJournal(const AudioStateJournal& journal, uint64_t currentPid,
                              bool ownerPidAlive, std::string_view currentBootId) noexcept;

// Post-restore safety check: verifies at least one non-virtual display output is enabled.
bool topologyHasActivePhysicalOutput(const std::vector<JournalDisplayOutput>& outputs) noexcept;

} // namespace satellite::screen
