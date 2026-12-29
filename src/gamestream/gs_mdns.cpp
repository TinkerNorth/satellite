// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_mdns.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace satellite::gamestream {
namespace {

std::string sanitizeLabel(std::string_view raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 63U));
    for (const char c : raw) {
        if (out.size() >= 63U) { break; }
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0 || c == '-' || c == '_' || c == ' ') {
            out.push_back(c);
        } else {
            out.push_back('-');
        }
    }
    if (out.empty()) { out = "Satellite"; }
    return out;
}

mdns::ResponseInputs toMdnsInputs(const NvStreamMdnsInputs& inputs) {
    mdns::ResponseInputs out;
    out.serviceType = MDNS_SERVICE_TYPE;
    out.instanceName = sanitizeLabel(inputs.instanceName);
    out.hostName = sanitizeLabel(inputs.hostLabel);
    out.udpPort = inputs.httpPort;
    out.ipv4 = inputs.ipv4;
    out.goodbye = inputs.goodbye;
    return out;
}

} // namespace

bool questionMatchesNvStream(const mdns::Question& question, const std::string& instanceFqdn,
                             const std::string& hostFqdn) {
    return mdns::classifyQuestions({question}, instanceFqdn, hostFqdn, MDNS_SERVICE_TYPE).matched;
}

size_t encodeNvStreamResponse(uint8_t* out, size_t outCap, uint16_t txId,
                              const NvStreamMdnsInputs& inputs) {
    return mdns::encodeResponse(out, outCap, txId, toMdnsInputs(inputs));
}

size_t encodeNvStreamAnnouncement(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs) {
    return mdns::encodeAnnouncement(out, outCap, toMdnsInputs(inputs));
}

size_t encodeNvStreamGoodbye(uint8_t* out, size_t outCap, const NvStreamMdnsInputs& inputs) {
    NvStreamMdnsInputs copy = inputs;
    copy.goodbye = true;
    return encodeNvStreamResponse(out, outCap, 0U, copy);
}

GameStreamMdnsAdvertiser::~GameStreamMdnsAdvertiser() { stop(); }

bool GameStreamMdnsAdvertiser::start(const std::string& instanceName, const std::string& hostLabel,
                                     uint16_t httpPort, std::array<uint8_t, 4> ipv4, bool hasIpv4) {
    mdns::ExtraService svc;
    svc.serviceType = MDNS_SERVICE_TYPE;
    svc.instanceName = sanitizeLabel(instanceName);
    svc.hostLabel = sanitizeLabel(hostLabel);
    svc.port = httpPort;
    svc.ipv4 = ipv4;
    svc.hasIpv4 = hasIpv4;
    mdns::registerExtraService(std::move(svc));
    running_.store(true, std::memory_order_release);
    return true;
}

void GameStreamMdnsAdvertiser::stop() {
    if (running_.exchange(false, std::memory_order_acq_rel)) {
        mdns::clearExtraService(MDNS_SERVICE_TYPE);
    }
}

} // namespace satellite::gamestream
