// SPDX-License-Identifier: LGPL-3.0-or-later

// DNS packets put together byte by byte, apart from the code that reads them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::test {

using DnsBytes = std::vector<uint8_t>;

inline constexpr uint16_t DNS_RESPONSE = 0x8400;
inline constexpr uint16_t DNS_A = 1;
inline constexpr uint16_t DNS_PTR = 12;
inline constexpr uint16_t DNS_TXT = 16;
inline constexpr uint16_t DNS_SRV = 33;

inline void addU16(DnsBytes& out, size_t value) {
    out.push_back(static_cast<uint8_t>(value / 0x100 % 0x100));
    out.push_back(static_cast<uint8_t>(value % 0x100));
}

// Labels, so that one may hold a dot.
inline DnsBytes dnsName(std::initializer_list<std::string_view> labels) {
    DnsBytes out;
    for (const std::string_view label : labels) {
        out.push_back(static_cast<uint8_t>(label.size()));
        out.insert(out.end(), label.begin(), label.end());
    }
    out.push_back(0);
    return out;
}

inline DnsBytes joined(std::initializer_list<DnsBytes> parts) {
    DnsBytes out;
    for (const DnsBytes& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

inline DnsBytes srvData(uint16_t port, const DnsBytes& host) {
    DnsBytes out{0, 0, 0, 0};
    addU16(out, port);
    return joined({out, host});
}

inline DnsBytes txtData(const std::vector<std::string>& entries) {
    DnsBytes out;
    for (const std::string& entry : entries) {
        out.push_back(static_cast<uint8_t>(entry.size()));
        out.insert(out.end(), entry.begin(), entry.end());
    }
    return out;
}

struct DnsRecord {
    DnsBytes name;
    uint16_t type = 0;
    uint32_t ttlS = 120;
    DnsBytes data;
    bool unique = true;
};

inline DnsBytes dnsPacket(const std::vector<DnsRecord>& answers,
                          const std::vector<DnsRecord>& additionals = {},
                          uint16_t flags = DNS_RESPONSE) {
    DnsBytes out;
    addU16(out, 0);
    addU16(out, flags);
    addU16(out, 0);
    addU16(out, answers.size());
    addU16(out, 0);
    addU16(out, additionals.size());
    for (const auto* section : {&answers, &additionals}) {
        for (const DnsRecord& record : *section) {
            out.insert(out.end(), record.name.begin(), record.name.end());
            addU16(out, record.type);
            addU16(out, record.unique ? 0x8001 : 1);
            addU16(out, record.ttlS / 0x10000);
            addU16(out, record.ttlS % 0x10000);
            addU16(out, record.data.size());
            out.insert(out.end(), record.data.begin(), record.data.end());
        }
    }
    return out;
}

} // namespace satellite::test
