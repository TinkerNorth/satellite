// SPDX-License-Identifier: LGPL-3.0-or-later

#include "machine_id.h"
#include "core/config_io.h"
#include "core/hex.h"
#include "core/tracked_mutex.h"

#include <sodium.h>

#include <filesystem>
#include <fstream>
#include <mutex>

namespace {
TrackedMutex g_machineIdMtx("machine.id");
std::string g_machineId;

} // namespace

std::string machineIdIn(const std::filesystem::path& file) {
    {
        std::ifstream in(file);
        std::string persisted;
        if (in && std::getline(in, persisted)) {
            while (!persisted.empty() && (persisted.back() == '\r' || persisted.back() == ' ')) {
                persisted.pop_back();
            }
            // Regenerate on corruption rather than advertise a junk id.
            if (isValidMachineId(persisted)) return persisted;
        }
    }

    uint8_t raw[16];
    randombytes_buf(raw, sizeof(raw));
    const std::string id = hexEncode(raw, sizeof(raw));

    // Best-effort persist: a failed write still leaves a valid id for this run;
    // the dish re-learns it on the next scan.
    std::ofstream out(file, std::ios::trunc);
    if (out) out << id << "\n";
    return id;
}

std::string ensureMachineId() {
    std::lock_guard<TrackedMutex> lk(g_machineIdMtx);
    if (g_machineId.empty()) g_machineId = machineIdIn(configFolder() / "machine-id");
    return g_machineId;
}
