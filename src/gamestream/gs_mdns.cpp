// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_mdns.h"

#include "core/byte_order.h"
#include "net/net_compat.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>

namespace satellite::gamestream {
namespace {

constexpr uint16_t DNS_FLAGS_RESPONSE = 0x8400U; // QR=1, AA=1
constexpr size_t DNS_HEADER_BYTES = 12U;

std::string sanitizeLabel(std::string_view raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 63U));
    for (const char c : raw) {
        if (out.size() >= 63U) { break; }
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0 || c == '-' || c == '_' || c == ' ') {
            out.push_back(c);
        } else {
            out.push_back('-');
        }
    }
    if (out.empty()) { out = "Satellite"; }
    return out;
}

bool appendU16(uint8_t* out, size_t cap, size_t& pos, uint16_t v) noexcept {
    if (pos + 2U > cap) { return false; }
    writeBE16(out + pos, v);
    pos += 2U;
    return true;
}

bool appendU32(uint8_t* out, size_t cap, size_t& pos, uint32_t v) noexcept {
    if (pos + 4U > cap) { return false; }
    writeBE32(out + pos, v);
    pos += 4U;
    return true;
}

bool appendRrHeader(uint8_t* out, size_t cap, size_t& pos, const std::string& name, uint16_t type,
                    uint16_t cls, uint32_t ttl, uint16_t rdLen) {
    const size_t nameLen = mdns::writeDnsName(out + pos, cap - pos, name);
    if (nameLen == 0U) { return false; }
    pos += nameLen;
    return appendU16(out, cap, pos, type) && appendU16(out, cap, pos, cls) &&
           appendU32(out, cap, pos, ttl) && appendU16(out, cap, pos, rdLen);
}

} // namespace

bool questionMatchesNvStream(const mdns::Question& question, const std::string& instanceFqdn,
                             const std::string& hostFqdn) {
    if ((question.type == mdns::TYPE_PTR || question.type == mdns::TYPE_ANY) &&
        mdns::nameEqCi(question.name, MDNS_SERVICE_TYPE)) {
        return true;
    }
    if ((question.type == mdns::TYPE_SRV || question.type == mdns::TYPE_TXT ||
         question.type == mdns::TYPE_ANY) &&
        mdns::nameEqCi(question.name, instanceFqdn)) {
        return true;
    }
    if ((question.type == mdns::TYPE_A || question.type == mdns::TYPE_ANY) &&
        mdns::nameEqCi(question.name, hostFqdn)) {
        return true;
    }
    return false;
}

size_t encodeNvStreamResponse(uint8_t* out, size_t outCap, uint16_t txId,
                              const NvStreamMdnsInputs& inputs) {
    if (out == nullptr || outCap < DNS_HEADER_BYTES) { return 0U; }

    const std::string instLabel = sanitizeLabel(inputs.instanceName);
    const std::string hostLabel = sanitizeLabel(inputs.hostLabel);
    const std::string instanceFqdn = instLabel + "." + MDNS_SERVICE_TYPE;
    const std::string hostFqdn = hostLabel + ".local.";

    const uint32_t serviceTtl = inputs.goodbye ? 0U : mdns::TTL_SERVICE;
    const uint32_t hostTtl = inputs.goodbye ? 0U : mdns::TTL_HOST;

    // Pre-encode variable rdata blocks so we know exact rdlengths.
    std::array<uint8_t, 260> ptrRdata{};
    const size_t ptrRdLen = mdns::writeDnsName(ptrRdata.data(), ptrRdata.size(), instanceFqdn);
    if (ptrRdLen == 0U) { return 0U; }

    std::array<uint8_t, 266> srvRdata{};
    writeBE16(srvRdata.data() + 0, 0U); // priority
    writeBE16(srvRdata.data() + 2, 0U); // weight
    writeBE16(srvRdata.data() + 4, inputs.httpPort);
    const size_t hostNameWireLen =
        mdns::writeDnsName(srvRdata.data() + 6, srvRdata.size() - 6U, hostFqdn);
    if (hostNameWireLen == 0U) { return 0U; }
    const size_t srvRdLen = 6U + hostNameWireLen;

    // RFC 6763 empty TXT record is a single 0x00 byte.
    const uint8_t emptyTxt = 0x00U;

    size_t pos = DNS_HEADER_BYTES;
    uint16_t anCount = 0U;

    // 1. PTR: _nvstream._tcp.local. -> <instance>._nvstream._tcp.local. (shared, no cache flush)
    if (!appendRrHeader(out, outCap, pos, MDNS_SERVICE_TYPE, mdns::TYPE_PTR, mdns::CLASS_IN,
                        serviceTtl, static_cast<uint16_t>(ptrRdLen)) ||
        pos + ptrRdLen > outCap) {
        return 0U;
    }
    std::memcpy(out + pos, ptrRdata.data(), ptrRdLen);
    pos += ptrRdLen;
    ++anCount;

    // 2. SRV: <instance>._nvstream._tcp.local. -> <host>.local.:httpPort (unique, cache flush)
    const uint16_t uniqueClass = mdns::CLASS_IN | mdns::CACHE_FLUSH_BIT;
    if (!appendRrHeader(out, outCap, pos, instanceFqdn, mdns::TYPE_SRV, uniqueClass, serviceTtl,
                        static_cast<uint16_t>(srvRdLen)) ||
        pos + srvRdLen > outCap) {
        return 0U;
    }
    std::memcpy(out + pos, srvRdata.data(), srvRdLen);
    pos += srvRdLen;
    ++anCount;

    // 3. TXT: <instance>._nvstream._tcp.local. -> 0x00 (unique, cache flush)
    if (!appendRrHeader(out, outCap, pos, instanceFqdn, mdns::TYPE_TXT, uniqueClass, serviceTtl,
                        1U) ||
        pos + 1U > outCap) {
        return 0U;
    }
    out[pos++] = emptyTxt;
    ++anCount;

    // 4. Optional A record: <host>.local. -> IPv4
    if (inputs.ipv4 != nullptr) {
        if (!appendRrHeader(out, outCap, pos, hostFqdn, mdns::TYPE_A, uniqueClass, hostTtl, 4U) ||
            pos + 4U > outCap) {
            return 0U;
        }
        std::memcpy(out + pos, inputs.ipv4, 4U);
        pos += 4U;
        ++anCount;
    }

    writeBE16(out + 0, txId);
    writeBE16(out + 2, DNS_FLAGS_RESPONSE);
    writeBE16(out + 4, 0U);      // QDCOUNT
    writeBE16(out + 6, anCount); // ANCOUNT
    writeBE16(out + 8, 0U);      // NSCOUNT
    writeBE16(out + 10, 0U);     // ARCOUNT
    return pos;
}

size_t encodeNvStreamAnnouncement(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs) {
    NvStreamMdnsInputs copy = inputs;
    copy.goodbye = false;
    return encodeNvStreamResponse(out, outCap, 0U, copy);
}

size_t encodeNvStreamGoodbye(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs) {
    NvStreamMdnsInputs copy = inputs;
    copy.goodbye = true;
    return encodeNvStreamResponse(out, outCap, 0U, copy);
}

GameStreamMdnsAdvertiser::~GameStreamMdnsAdvertiser() { stop(); }

bool GameStreamMdnsAdvertiser::start(std::string instanceName, std::string hostLabel,
                                     uint16_t httpPort, std::array<uint8_t, 4> ipv4, bool hasIpv4) {
    stop();
    instanceName_ = std::move(instanceName);
    hostLabel_ = std::move(hostLabel);
    httpPort_ = httpPort;
    ipv4_ = ipv4;
    hasIpv4_ = hasIpv4;
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { runLoop(); });
    return true;
}

void GameStreamMdnsAdvertiser::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) { worker_.join(); }
    running_.store(false, std::memory_order_release);
}

void GameStreamMdnsAdvertiser::runLoop() {
    netInit();
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        running_.store(false, std::memory_order_release);
        return;
    }

    const int yes = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#ifdef SO_REUSEPORT
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&yes), sizeof(yes));
#endif
    netSetRecvTimeoutMs(sock, 100U);

    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_port = htons(mdns::MULTICAST_PORT);
    bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    const bool bound =
        ::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0;

    ip_mreq mreq{};
    ::inet_pton(AF_INET, mdns::MULTICAST_GROUP_V4, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    ::setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq),
                 sizeof(mreq));

    sockaddr_in mcastDest{};
    mcastDest.sin_family = AF_INET;
    mcastDest.sin_port = htons(mdns::MULTICAST_PORT);
    ::inet_pton(AF_INET, mdns::MULTICAST_GROUP_V4, &mcastDest.sin_addr);

    NvStreamMdnsInputs inputs;
    inputs.instanceName = instanceName_;
    inputs.hostLabel = hostLabel_;
    inputs.httpPort = httpPort_;
    inputs.ipv4 = hasIpv4_ ? ipv4_.data() : nullptr;

    const std::string instanceFqdn = sanitizeLabel(instanceName_) + "." + MDNS_SERVICE_TYPE;
    const std::string hostFqdn = sanitizeLabel(hostLabel_) + ".local.";

    std::array<uint8_t, 1500> txBuf{};
    const size_t annLen = encodeNvStreamAnnouncement(txBuf.data(), txBuf.size(), inputs);
    if (annLen > 0U) {
        ::sendto(sock, reinterpret_cast<const char*>(txBuf.data()), static_cast<int>(annLen), 0,
                 reinterpret_cast<const sockaddr*>(&mcastDest), sizeof(mcastDest));
    }

    std::array<uint8_t, 1500> rxBuf{};
    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (!bound) {
            netSleepMs(50U);
            continue;
        }
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const int n =
            ::recvfrom(sock, reinterpret_cast<char*>(rxBuf.data()), static_cast<int>(rxBuf.size()),
                       0, reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) { continue; }

        mdns::Header hdr{};
        std::vector<mdns::Question> questions;
        if (!mdns::parsePacket(rxBuf.data(), static_cast<size_t>(n), hdr, questions)) { continue; }
        if ((hdr.flags & 0x8000U) != 0U) { continue; } // ignore responses

        bool matched = false;
        bool wantUnicast = false;
        for (const auto& q : questions) {
            if (questionMatchesNvStream(q, instanceFqdn, hostFqdn)) {
                matched = true;
                if (q.unicastResponse) { wantUnicast = true; }
            }
        }
        if (!matched) { continue; }

        const size_t respLen = encodeNvStreamResponse(txBuf.data(), txBuf.size(), hdr.id, inputs);
        if (respLen > 0U) {
            const sockaddr_in& dest = wantUnicast ? src : mcastDest;
            ::sendto(sock, reinterpret_cast<const char*>(txBuf.data()), static_cast<int>(respLen),
                     0, reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
        }
    }

    // Emit TTL=0 goodbye packet so LAN clients drop the service immediately.
    const size_t byeLen = encodeNvStreamGoodbye(txBuf.data(), txBuf.size(), inputs);
    if (byeLen > 0U) {
        ::sendto(sock, reinterpret_cast<const char*>(txBuf.data()), static_cast<int>(byeLen), 0,
                 reinterpret_cast<const sockaddr*>(&mcastDest), sizeof(mcastDest));
    }

    ::setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, reinterpret_cast<const char*>(&mreq),
                 sizeof(mreq));
    closesocket(sock);
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::gamestream
