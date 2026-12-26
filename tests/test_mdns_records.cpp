// SPDX-License-Identifier: LGPL-3.0-or-later
// The records of a DNS response, and the questions of a search, byte by byte.
#include "mdns_test_packets.h"

#include "core/ipv4_util.h"
#include "net/mdns_protocol.h"
#include "net/mdns_records.h"
#include "test_util.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <variant>
#include <vector>

using namespace satellite::test;

namespace {

mdns::WireName wire(std::initializer_list<std::string_view> labels) {
    const DnsBytes bytes = dnsName(labels);
    return {bytes.begin(), bytes.end()};
}

const DnsBytes& service() {
    static const DnsBytes name = dnsName({"_googlecast", "_tcp", "local"});
    return name;
}

std::vector<mdns::Record> readAll(const DnsBytes& packet) {
    const auto records = mdns::readResponse(packet);
    EXPECT(records.has_value());
    return records.value_or(std::vector<mdns::Record>{});
}

template <typename T> T dataOf(const std::vector<mdns::Record>& records, size_t at) {
    const auto* const data = at < records.size() ? std::get_if<T>(&records[at].data) : nullptr;
    EXPECT_TELLING(data != nullptr, "record " << at << " of " << records.size());
    return data != nullptr ? *data : T{};
}

void aRecordedAnswerIsReadInFull() {
    TEST("the answer of a Cast device, as it was recorded, is read in full");
    std::ifstream in(std::string(CAST_FIXTURES) + "/test_tv_mdns.bin", std::ios::binary);
    const std::string raw{std::istreambuf_iterator<char>(in), {}};
    const auto records = readAll({raw.begin(), raw.end()});
    EXPECT_EQ(records.size(), 4U);

    const std::string id = "ab1a2ebbfbfd90eb7ba050ca3c6456ac";
    const auto instance = wire({"Chromecast-" + id, "_googlecast", "_tcp", "local"});
    const auto host = wire({"ab1a2ebb-fbfd-90eb-7ba0-50ca3c6456ac", "local"});
    EXPECT(dataOf<mdns::PointerData>(records, 0).target == instance);
    const auto text = dataOf<mdns::TextData>(records, 1).entries;
    EXPECT_EQ(text.size(), 12U);
    EXPECT(!text.empty() && text[0] == "id=" + id);
    EXPECT(dataOf<mdns::ServiceData>(records, 2).host == host);
    EXPECT_EQ(dataOf<mdns::ServiceData>(records, 2).port, 8009);
    EXPECT_EQ(dataOf<mdns::AddressData>(records, 3).ipv4, satellite::parseIPv4Nbo("127.0.0.1"));
    if (records.size() != 4) return;
    EXPECT_EQ(records[0].ttlS, 4500U);
    EXPECT_EQ(records[3].ttlS, 120U);
    EXPECT(!records[0].unique && records[1].unique && records[2].unique && records[3].unique);
    EXPECT(records[2].name == instance && records[3].name == host);
}

void compressedNamesAreFollowed() {
    TEST("a name that points back into the packet is read, and one that points ahead is not");
    // The service's name stands at 12; the instance is one label and a pointer to it.
    DnsBytes instance{4, 'T', '.', 'V', '1', 0xC0, 12};
    const auto records = readAll(
        dnsPacket({{service(), DNS_PTR, 120, instance, false}},
                  {{instance, DNS_SRV, 120, srvData(8009, {2, 't', 'v', 0xC0, 24}), true}}));
    EXPECT(dataOf<mdns::PointerData>(records, 0).target ==
           wire({"T.V1", "_googlecast", "_tcp", "local"}));
    EXPECT(dataOf<mdns::ServiceData>(records, 1).host == wire({"tv", "_tcp", "local"}));

    const DnsBytes ahead{4, 'T', '.', 'V', '1', 0xC1, 0};
    EXPECT(readAll(dnsPacket({{service(), DNS_PTR, 120, ahead, false}})).empty());
    const DnsBytes itself{0xC0, 47};
    EXPECT(readAll(dnsPacket({{service(), DNS_PTR, 120, itself, false}})).empty());
}

void whatIsNoAnswerIsRefused() {
    TEST("a query, an error and bytes that do not hold together say nothing");
    const DnsRecord record{service(), DNS_PTR, 120, dnsName({"a", "local"}), false};
    EXPECT(!mdns::readResponse(dnsPacket({record}, {}, 0)).has_value());
    EXPECT(!mdns::readResponse(dnsPacket({record}, {}, 0x8403)).has_value()); // NXDOMAIN
    EXPECT(!mdns::readResponse(dnsPacket({record}, {}, 0x8C00)).has_value()); // another opcode
    const DnsBytes whole = dnsPacket({record, record}, {record});
    EXPECT_EQ(readAll(whole).size(), 3U);
    for (size_t size = 0; size < whole.size(); size++) {
        const DnsBytes part(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT_TELLING(!mdns::readResponse(part).has_value(), "the first " << size);
    }
}

void aRecordThatSaysNothingIsLeftOut() {
    TEST("a record whose data does not fit its type is left out, and the others are read");
    const DnsRecord good{service(), DNS_PTR, 120, dnsName({"a", "local"}), false};
    DnsBytes tooLong = dnsName({"a", "local"});
    tooLong.push_back(0);
    const struct {
        const char* what;
        DnsRecord bad;
    } rows[] = {
        {"an address of three bytes", {service(), DNS_A, 120, {1, 2, 3}, true}},
        {"an address of IPv6", {service(), 28, 120, DnsBytes(16, 1), true}},
        {"a pointer with something behind it", {service(), DNS_PTR, 120, tooLong, false}},
        {"a service with no host", {service(), DNS_SRV, 120, {0, 0, 0, 0, 1, 1}, true}},
        {"a text that ends early", {service(), DNS_TXT, 120, {5, 'a', '=', 'b'}, true}},
    };
    for (const auto& row : rows) {
        const auto records = readAll(dnsPacket({row.bad, good}));
        EXPECT_TELLING(records.size() == 1, row.what << ": " << records.size());
        EXPECT(dataOf<mdns::PointerData>(records, 0).target == wire({"a", "local"}));
    }
}

void otherClassesAreLeftOut() {
    TEST("a record that is not of the Internet class is left out");
    DnsBytes packet = dnsPacket({{service(), DNS_A, 120, {10, 0, 0, 1}, false}});
    const size_t classAt = 12 + service().size() + 2;
    packet[classAt + 1] = 3;
    EXPECT(readAll(packet).empty());
}

void namesAreTheSameInAnyCase() {
    TEST("names are the same in any case, and an instance is one label under its service");
    const auto parent = mdns::wireName("_googlecast._tcp.local.");
    EXPECT(parent == wire({"_googlecast", "_tcp", "local"}));
    EXPECT(mdns::nameEqCi(parent, wire({"_GoogleCast", "_TCP", "Local"})));
    EXPECT(!mdns::nameEqCi(parent, wire({"_googlecast", "_udp", "local"})));
    EXPECT(!mdns::nameEqCi(parent, wire({"_tcp", "local"})));
    EXPECT(mdns::isInstanceOf(wire({"T.V", "_GOOGLECAST", "_tcp", "local"}), parent));
    EXPECT(!mdns::isInstanceOf(wire({"a", "b", "_googlecast", "_tcp", "local"}), parent));
    EXPECT(!mdns::isInstanceOf(parent, parent));
    EXPECT(!mdns::isInstanceOf(wire({"a", "_googlecast", "_udp", "local"}), parent));
    EXPECT(!mdns::isInstanceOf(wire({"local"}), parent));
}

void sameDataIsTheSameSaying() {
    TEST("two records say the same when their data does, names in any case");
    const mdns::RecordData pointer = mdns::PointerData{wire({"a", "local"})};
    EXPECT(mdns::sameData(pointer, mdns::PointerData{wire({"A", "local"})}));
    EXPECT(!mdns::sameData(pointer, mdns::PointerData{wire({"b", "local"})}));
    const mdns::RecordData service = mdns::ServiceData{wire({"a", "local"}), 8009};
    EXPECT(mdns::sameData(service, mdns::ServiceData{wire({"A", "local"}), 8009}));
    EXPECT(!mdns::sameData(service, mdns::ServiceData{wire({"a", "local"}), 8010}));
    EXPECT(!mdns::sameData(service, pointer));
    EXPECT(mdns::sameData(mdns::TextData{{"a=b"}}, mdns::TextData{{"a=b"}}));
    EXPECT(!mdns::sameData(mdns::TextData{{"a=b"}}, mdns::TextData{{"a=B"}}));
    EXPECT(!mdns::sameData(mdns::AddressData{1}, mdns::AddressData{2}));
}

DnsBytes headerOf(uint16_t flags, uint8_t questions, uint8_t answers) {
    DnsBytes out{0, 0};
    addU16(out, flags);
    return joined({out, {0, questions, 0, answers, 0, 0, 0, 0}});
}

void aSearchAsksForTheService() {
    TEST("a search asks who offers the service, and names those it knows");
    const auto name = mdns::wireName("_googlecast._tcp.local.");
    const auto packets = mdns::writeBrowse(name, {});
    EXPECT_EQ(packets.size(), 1U);
    if (packets.size() != 1) return;
    EXPECT(packets[0] == joined({headerOf(0, 1, 0), service(), {0, 12, 0, 1}}));

    const mdns::Known known[] = {{wire({"T.V", "_googlecast", "_tcp", "local"}), 300}};
    const auto knowing = mdns::writeBrowse(name, known);
    const DnsBytes target = dnsName({"T.V", "_googlecast", "_tcp", "local"});
    EXPECT_EQ(knowing.size(), 1U);
    if (knowing.size() != 1) return;
    EXPECT(knowing[0] == joined({headerOf(0, 1, 1),
                                 service(),
                                 {0, 12, 0, 1},
                                 service(),
                                 {0, 12, 0, 1, 0, 0, 1, 44, 0, 28},
                                 target}));

    // And this PC's own responder reads it as the query it is.
    mdns::Header header;
    std::vector<mdns::Question> questions;
    std::vector<mdns::Answer> answers;
    EXPECT(mdns::parsePacket(knowing[0].data(), knowing[0].size(), header, questions, answers));
    EXPECT(questions.size() == 1 && questions[0].name == "_googlecast._tcp.local." &&
           !questions[0].unicastResponse);
    EXPECT(answers.size() == 1 && answers[0].ttl == 300);
}

void aLongListOfKnownOnesIsCutUp() {
    TEST("more known ones than a packet holds follow in packets of their own");
    const auto name = mdns::wireName("_googlecast._tcp.local.");
    std::vector<mdns::Known> known;
    known.reserve(40);
    for (int i = 0; i < 40; i++) {
        known.push_back(
            {wire({std::string(60, 'a') + std::to_string(i), "_googlecast", "_tcp", "local"}),
             100});
    }
    const auto packets = mdns::writeBrowse(name, known);
    EXPECT_TELLING(packets.size() > 2, packets.size());
    size_t told = 0;
    for (size_t i = 0; i < packets.size(); i++) {
        mdns::Header header;
        std::vector<mdns::Question> questions;
        std::vector<mdns::Answer> answers;
        EXPECT(packets[i].size() <= 1400);
        EXPECT(mdns::parsePacket(packets[i].data(), packets[i].size(), header, questions, answers));
        EXPECT_EQ(questions.size(), i == 0 ? 1U : 0U);
        const bool more = i + 1 < packets.size();
        EXPECT_EQ(header.flags, more ? 0x0200 : 0); // "truncated": more are coming
        told += answers.size();
    }
    EXPECT_EQ(told, known.size());
}

void questionsShareAPacket() {
    TEST("questions share a packet until it is full");
    const mdns::Asked two[] = {{wire({"T.V", "_googlecast", "_tcp", "local"}), mdns::TYPE_SRV},
                               {wire({"tv", "local"}), mdns::TYPE_A}};
    const auto packets = mdns::writeQuestions(two);
    EXPECT_EQ(packets.size(), 1U);
    if (packets.size() != 1) return;
    EXPECT(packets[0] == joined({headerOf(0, 2, 0),
                                 dnsName({"T.V", "_googlecast", "_tcp", "local"}),
                                 {0, 33, 0, 1},
                                 dnsName({"tv", "local"}),
                                 {0, 1, 0, 1}}));
    EXPECT(mdns::writeQuestions({}).empty());

    const std::vector<mdns::Asked> many(100, two[0]);
    size_t asked = 0;
    for (const mdns::Packet& packet : mdns::writeQuestions(many)) {
        mdns::Header header;
        std::vector<mdns::Question> questions;
        EXPECT(packet.size() <= 1400);
        EXPECT(mdns::parsePacket(packet.data(), packet.size(), header, questions));
        EXPECT_EQ(header.flags, 0);
        asked += questions.size();
    }
    EXPECT_EQ(asked, many.size());
}

} // namespace

int main() {
    return satellite::test::runMain("test_mdns_records", [] {
        aRecordedAnswerIsReadInFull();
        compressedNamesAreFollowed();
        whatIsNoAnswerIsRefused();
        aRecordThatSaysNothingIsLeftOut();
        otherClassesAreLeftOut();
        namesAreTheSameInAnyCase();
        sameDataIsTheSameSaying();
        aSearchAsksForTheService();
        aLongListOfKnownOnesIsCutUp();
        questionsShareAPacket();
    });
}
