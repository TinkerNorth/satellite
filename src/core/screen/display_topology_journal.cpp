// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_topology_journal.h"

#include "core/json.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

bool isStaleDirtyJournal(bool dirty, uint64_t ownerPid, std::string_view journalBootId,
                         uint64_t currentPid, bool ownerPidAlive,
                         std::string_view currentBootId) noexcept {
    if (!dirty) return false;
    if (!currentBootId.empty() && !journalBootId.empty() && journalBootId != currentBootId) {
        return true;
    }
    if (ownerPid == 0ULL) return true;
    if (ownerPid != currentPid) return true;
    return !ownerPidAlive;
}

} // namespace

std::string serializeDisplayTopologyJournal(const DisplayTopologyJournal& journal) {
    JsonOut j;
    j["version"] = journal.version;
    j["dirty"] = journal.dirty;
    j["ownerPid"] = journal.ownerPid;
    j["bootId"] = journal.bootId;
    j["startedAtMs"] = journal.startedAtMs;
    j["platform"] = journal.platform;
    j["rawWindowsPaths"] = journal.rawWindowsPaths;
    j["rawWindowsModes"] = journal.rawWindowsModes;

    JsonOut outputs = JsonOut::array();
    for (const JournalDisplayOutput& out : journal.outputs) {
        JsonOut o;
        o["id"] = out.id;
        o["name"] = out.name;
        o["enabled"] = out.enabled;
        o["primary"] = out.primary;
        o["isVirtual"] = out.isVirtual;
        o["width"] = out.width;
        o["height"] = out.height;
        o["refreshHz"] = out.refreshHz;
        o["posX"] = out.posX;
        o["posY"] = out.posY;
        o["scaleMilli"] = out.scaleMilli;
        o["rotation"] = out.rotation;
        o["devnodeInstanceId"] = out.devnodeInstanceId;
        outputs.push_back(std::move(o));
    }
    j["outputs"] = std::move(outputs);

    JsonOut disabled = JsonOut::array();
    for (const std::string& id : journal.disabledDevnodeIds) disabled.push_back(id);
    j["disabledDevnodeIds"] = std::move(disabled);
    return jsonDumpPretty(j) + "\n";
}

std::optional<DisplayTopologyJournal> parseDisplayTopologyJournal(std::string_view text) {
    Json j;
    if (!jsonParse(std::string(text), j) || !j.is_object()) return std::nullopt;

    long ver = 0;
    if (!jsonTryInt(j, "version", ver) || ver != TOPOLOGY_JOURNAL_VERSION) return std::nullopt;

    DisplayTopologyJournal out;
    out.version = static_cast<int>(ver);
    out.dirty = jsonBool(j, "dirty", false);
    uint64_t pid = 0ULL;
    if (jsonTryU64(j, "ownerPid", pid)) out.ownerPid = pid;
    out.bootId = jsonStr(j, "bootId");
    int64_t started = 0;
    if (jsonTryI64(j, "startedAtMs", started)) out.startedAtMs = started;
    out.platform = jsonStr(j, "platform");
    out.rawWindowsPaths = jsonStr(j, "rawWindowsPaths");
    out.rawWindowsModes = jsonStr(j, "rawWindowsModes");

    if (const auto it = j.find("outputs"); it != j.end() && it->is_array()) {
        for (const Json& item : *it) {
            if (!item.is_object()) continue;
            JournalDisplayOutput d;
            d.id = jsonStr(item, "id");
            d.name = jsonStr(item, "name");
            d.enabled = jsonBool(item, "enabled", true);
            d.primary = jsonBool(item, "primary", false);
            d.isVirtual = jsonBool(item, "isVirtual", false);
            long v = 0;
            if (jsonTryInt(item, "width", v) && v >= 0) d.width = static_cast<uint32_t>(v);
            if (jsonTryInt(item, "height", v) && v >= 0) d.height = static_cast<uint32_t>(v);
            if (jsonTryInt(item, "refreshHz", v) && v >= 0) d.refreshHz = static_cast<uint32_t>(v);
            if (jsonTryInt(item, "posX", v)) d.posX = static_cast<int32_t>(v);
            if (jsonTryInt(item, "posY", v)) d.posY = static_cast<int32_t>(v);
            if (jsonTryInt(item, "scaleMilli", v) && v > 0) {
                d.scaleMilli = static_cast<uint32_t>(v);
            }
            if (jsonTryInt(item, "rotation", v) && v >= 0) d.rotation = static_cast<uint32_t>(v);
            d.devnodeInstanceId = jsonStr(item, "devnodeInstanceId");
            out.outputs.push_back(std::move(d));
        }
    }

    if (const auto it = j.find("disabledDevnodeIds"); it != j.end() && it->is_array()) {
        for (const Json& item : *it) {
            if (item.is_string()) out.disabledDevnodeIds.push_back(item.get<std::string>());
        }
    }

    return out;
}

std::string serializeAudioStateJournal(const AudioStateJournal& journal) {
    JsonOut j;
    j["version"] = journal.version;
    j["dirty"] = journal.dirty;
    j["ownerPid"] = journal.ownerPid;
    j["bootId"] = journal.bootId;
    j["startedAtMs"] = journal.startedAtMs;
    j["platform"] = journal.platform;
    j["previousDefaultDeviceId"] = journal.previousDefaultDeviceId;
    j["previousDefaultDeviceName"] = journal.previousDefaultDeviceName;
    j["wasMuted"] = journal.wasMuted;
    j["muteAppliedBySatellite"] = journal.muteAppliedBySatellite;
    j["virtualSinkName"] = journal.virtualSinkName;
    return jsonDumpPretty(j) + "\n";
}

std::optional<AudioStateJournal> parseAudioStateJournal(std::string_view text) {
    Json j;
    if (!jsonParse(std::string(text), j) || !j.is_object()) return std::nullopt;

    long ver = 0;
    if (!jsonTryInt(j, "version", ver) || ver != TOPOLOGY_JOURNAL_VERSION) return std::nullopt;

    AudioStateJournal out;
    out.version = static_cast<int>(ver);
    out.dirty = jsonBool(j, "dirty", false);
    uint64_t pid = 0ULL;
    if (jsonTryU64(j, "ownerPid", pid)) out.ownerPid = pid;
    out.bootId = jsonStr(j, "bootId");
    int64_t started = 0;
    if (jsonTryI64(j, "startedAtMs", started)) out.startedAtMs = started;
    out.platform = jsonStr(j, "platform");
    out.previousDefaultDeviceId = jsonStr(j, "previousDefaultDeviceId");
    out.previousDefaultDeviceName = jsonStr(j, "previousDefaultDeviceName");
    out.wasMuted = jsonBool(j, "wasMuted", false);
    out.muteAppliedBySatellite = jsonBool(j, "muteAppliedBySatellite", false);
    out.virtualSinkName = jsonStr(j, "virtualSinkName");
    return out;
}

bool shouldReplayDisplayJournal(const DisplayTopologyJournal& journal, uint64_t currentPid,
                                bool ownerPidAlive, std::string_view currentBootId) noexcept {
    return isStaleDirtyJournal(journal.dirty, journal.ownerPid, journal.bootId, currentPid,
                               ownerPidAlive, currentBootId);
}

bool shouldReplayAudioJournal(const AudioStateJournal& journal, uint64_t currentPid,
                              bool ownerPidAlive, std::string_view currentBootId) noexcept {
    return isStaleDirtyJournal(journal.dirty, journal.ownerPid, journal.bootId, currentPid,
                               ownerPidAlive, currentBootId);
}

bool topologyHasActivePhysicalOutput(const std::vector<JournalDisplayOutput>& outputs) noexcept {
    return std::any_of(outputs.begin(), outputs.end(), [](const JournalDisplayOutput& out) {
        return !out.isVirtual && out.enabled;
    });
}

} // namespace satellite::screen
