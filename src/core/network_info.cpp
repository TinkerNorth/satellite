// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/network_info.h"

#include "core/bits.h"
#include "core/ipv4_util.h"
#include "core/json.h"

#include <string>
#include <vector>

bool isPrivateIPv4(const std::string& ip) {
    const uint32_t nbo = satellite::parseIPv4Nbo(ip);
    if (nbo == 0U) return false;
    const uint8_t a = satellite::bits::byteOf(nbo, 0U);
    const uint8_t b = satellite::bits::byteOf(nbo, 1U);
    if (a == 10U) return true;
    if (a == 172U && b >= 16U && b <= 31U) return true;
    if (a == 192U && b == 168U) return true;
    return false;
}

int pickAutoInterface(const std::vector<LocalInterface>& ifaces) {
    for (size_t i = 0; i < ifaces.size(); ++i) {
        if (!ifaces[i].ipv4.empty() && ifaces[i].physical && ifaces[i].privateIp) {
            return static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < ifaces.size(); ++i) {
        if (!ifaces[i].ipv4.empty() && ifaces[i].privateIp) { return static_cast<int>(i); }
    }
    for (size_t i = 0; i < ifaces.size(); ++i) {
        if (!ifaces[i].ipv4.empty() && ifaces[i].physical) { return static_cast<int>(i); }
    }
    for (size_t i = 0; i < ifaces.size(); ++i) {
        if (!ifaces[i].ipv4.empty()) { return static_cast<int>(i); }
    }
    return -1;
}

int chooseInterface(const std::vector<LocalInterface>& ifaces, const std::string& selectedName) {
    if (!selectedName.empty()) {
        for (size_t i = 0; i < ifaces.size(); ++i) {
            if (ifaces[i].name == selectedName && !ifaces[i].ipv4.empty()) {
                return static_cast<int>(i);
            }
        }
    }
    return pickAutoInterface(ifaces);
}

static satellite::JsonOut interfaceJson(const LocalInterface& f) {
    satellite::JsonOut j;
    j["name"] = f.name;
    j["ip"] = f.ipv4;
    if (!f.mac.empty()) j["mac"] = f.mac;
    j["category"] = f.category;
    j["physical"] = f.physical;
    j["private"] = f.privateIp;
    return j;
}

std::string buildNetworkInfoJson(const NetworkInfo& info) {
    satellite::JsonOut j;
    j["lanIp"] = info.lanIp;
    j["device"] = info.device;
    j["category"] = info.category;
    j["selected"] = info.selected;
    j["allowPublic"] = info.allowPublic;
    j["ports"] = {{"udp", info.udpPort},       {"screen", info.screenPort},
                  {"web", info.webPort},       {"discovery", info.discPort},
                  {"client", info.clientPort}, {"mdns", info.mdnsPort}};
    j["firewall"] = {{"supported", info.firewallSupported}, {"state", info.firewallState}};
    satellite::JsonOut ifaces = satellite::JsonOut::array();
    for (const auto& f : info.interfaces) ifaces.push_back(interfaceJson(f));
    j["interfaces"] = std::move(ifaces);
    return satellite::jsonDump(j);
}
