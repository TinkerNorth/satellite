// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pairing_service.h"
#include "app/app_state.h"
#include "config.h"
#include "core/hex.h"
#include "core/types.h"
#include "pairing.h"

#include <sodium.h>

#include <algorithm>

namespace {
// Mint a fresh 32-byte pairing key as hex; the caller persists it.
satellite::SecretText mintPairingKeyHex() {
    satellite::SecretArray<32> key;
    randombytes_buf(key.data(), key.size());
    return satellite::hexEncodeSecret(key.data(), key.size());
}

bool replaceDevice(Config& cfg, PairedDevice& dev) {
    auto& devs = cfg.pairedDevices;
    bool existed = false;
    for (const PairedDevice& existing : devs) {
        if (existing.id == dev.id) {
            dev.role = existing.role;
            if (dev.formFactor.empty()) dev.formFactor = existing.formFactor;
            if (dev.platform.empty()) dev.platform = existing.platform;
            existed = true;
            break;
        }
    }
    if (!existed) { dev.role = devs.empty() ? DeviceRole::Admin : DeviceRole::Guest; }
    devs.erase(std::remove_if(devs.begin(), devs.end(),
                              [&](const PairedDevice& d) { return d.id == dev.id; }),
               devs.end());
    devs.push_back(dev);
    return true;
}

bool removeDevice(Config& cfg, const std::string& deviceId, bool& removed) {
    auto& devs = cfg.pairedDevices;
    const size_t before = devs.size();
    devs.erase(std::remove_if(devs.begin(), devs.end(),
                              [&](const PairedDevice& d) { return d.id == deviceId; }),
               devs.end());
    removed = devs.size() != before;
    return removed;
}

bool rekeyDevice(Config& cfg, const std::string& deviceId, const std::string& clientIP,
                 satellite::SecretText& outKeyHex, bool& rotated) {
    for (auto& d : cfg.pairedDevices) {
        if (d.id != deviceId) continue;
        outKeyHex = mintPairingKeyHex();
        d.sharedKeyHex = outKeyHex;
        d.lastIP = clientIP;
        d.pairedAt = getCurrentDate();
        rotated = true;
        return true;
    }
    return false;
}

bool refreshDevice(Config& cfg, const std::string& deviceId, const std::string& clientIP,
                   const std::string& deviceName, const std::string& formFactor,
                   const std::string& platform) {
    for (auto& d : cfg.pairedDevices) {
        if (d.id != deviceId) continue;
        const std::string nextFormFactor = formFactor.empty() ? d.formFactor : formFactor;
        const std::string nextPlatform = platform.empty() ? d.platform : platform;
        if (d.lastIP == clientIP && d.name == deviceName && d.formFactor == nextFormFactor &&
            d.platform == nextPlatform) {
            return false;
        }
        d.lastIP = clientIP;
        d.name = deviceName;
        d.formFactor = nextFormFactor;
        d.platform = nextPlatform;
        return true;
    }
    return false;
}
} // namespace

DeviceRole upsertPairedDevice(const std::string& deviceId, const std::string& deviceName,
                              const std::string& clientIP, std::string_view sharedKeyHex) {
    PairedDevice dev;
    dev.id = deviceId;
    dev.name = deviceName.empty() ? ("Device-" + deviceId.substr(0, 8)) : deviceName;
    dev.lastIP = clientIP;
    dev.pairedAt = getCurrentDate();
    dev.sharedKeyHex = sharedKeyHex;
    g_configStore->update([&dev](Config& cfg) { return replaceDevice(cfg, dev); });
    return dev.role;
}

bool setPairedDeviceRole(const std::string& deviceId, DeviceRole role) {
    bool updated = false;
    g_configStore->update([&](Config& cfg) {
        for (auto& d : cfg.pairedDevices) {
            if (d.id != deviceId) continue;
            updated = true;
            if (d.role == role) return false;
            d.role = role;
            return true;
        }
        return false;
    });
    return updated;
}

bool rotatePairedDeviceKey(const std::string& deviceId, const std::string& clientIP,
                           satellite::SecretText& outKeyHex) {
    bool rotated = false;
    g_configStore->update(
        [&](Config& cfg) { return rekeyDevice(cfg, deviceId, clientIP, outKeyHex, rotated); });
    return rotated;
}

bool confirmPairing(const std::string& deviceId) {
    const satellite::SecretText keyHex = mintPairingKeyHex();
    std::string name, ip;
    if (!acceptPairRequestConfirmed(deviceId, keyHex.view(), name, ip)) {
        logMsg(LogLevel::WARN, "pairing",
               "Accept for " + deviceId +
                   " did nothing; the request already expired or was withdrawn. Ask the device "
                   "to tap Pair again");
        return false;
    }
    upsertPairedDevice(deviceId, name, ip, keyHex.view());
    logMsg(LogLevel::INFO, "pairing", "Paired device via prompt: " + deviceId + " (" + ip + ")");
    return true;
}

bool declinePairing(const std::string& deviceId) { return denyPairRequest(deviceId); }

bool findPairedDevice(const std::string& deviceId, PairedDevice& out) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    for (const auto& d : cfg->pairedDevices) {
        if (d.id != deviceId) continue;
        out = d;
        return true;
    }
    return false;
}

void refreshPairedDeviceIdentity(const std::string& deviceId, const std::string& clientIP,
                                 const std::string& deviceName, const std::string& formFactor,
                                 const std::string& platform) {
    g_configStore->update([&](Config& cfg) {
        return refreshDevice(cfg, deviceId, clientIP, deviceName, formFactor, platform);
    });
}

bool forgetPairedDevice(const std::string& deviceId) {
    bool removed = false;
    g_configStore->update([&](Config& cfg) { return removeDevice(cfg, deviceId, removed); });
    return removed;
}
