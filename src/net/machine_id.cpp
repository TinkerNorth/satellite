// SPDX-License-Identifier: LGPL-3.0-or-later

#include "machine_id.h"
#include "core/hex.h"
#include "core/tracked_mutex.h"
#include "net/config_io.h"
#include "net/own_files.h"

#include <sodium.h>

#include <mutex>

namespace {
TrackedMutex g_machineIdMtx("machine.id");
std::string g_machineId;

// What an editor leaves behind the id, a blank or other line ends, is no part of it.
std::string idIn(std::string_view bytes) {
    std::string id(bytes.substr(0, bytes.find('\n')));
    while (!id.empty() && (id.back() == '\r' || id.back() == ' ')) id.pop_back();
    return isValidMachineId(id) ? id : std::string();
}

std::string newId() {
    uint8_t raw[16];
    randombytes_buf(raw, sizeof(raw));
    return hexEncode(raw, sizeof(raw));
}

} // namespace

std::string machineIdIn(const std::filesystem::path& file) {
    using satellite::OwnFiles;
    OwnFiles files({{file, /*isSecret=*/false}});
    const OwnFiles::Found found = files.read(
        [](const OwnFiles::Contents& contents) { return !idIn(contents.front().view()).empty(); });
    if (!found.contents.empty()) return idIn(found.contents.front().view());
    const std::string id = newId();
    return files.save({satellite::SecretText(id + "\n")}) ? id : std::string();
}

std::string ensureMachineId() {
    std::lock_guard<TrackedMutex> lk(g_machineIdMtx);
    if (g_machineId.empty()) g_machineId = machineIdIn(configFolder() / "machine-id");
    return g_machineId;
}
