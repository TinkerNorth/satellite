// SPDX-License-Identifier: LGPL-3.0-or-later
// Which Cast devices are around, from what they say, and what is asked of them and when.
#include "mdns_test_packets.h"

#include "core/ipv4_util.h"
#include "net/cast_directory.h"
#include "net/mdns_protocol.h"
#include "test_util.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace satellite::test;
using satellite::cast::AnnouncedDevice;
using satellite::cast::CastDirectory;
using satellite::cast::SECOND;
using satellite::cast::TimeMs;

namespace {

constexpr TimeMs HOUR = 3600 * SECOND;

// A device as it announces itself.
struct Tv {
    std::string label = "Chromecast-1";
    std::string host = "tv-1";
    std::vector<std::string> text = {"id=aa01", "fn=Living room TV", "md=Chromecast", "ca=4101"};
    std::string address = "192.168.1.20";
    uint16_t port = 8009;
    uint32_t hostTtlS = 120;
    uint32_t longTtlS = 4500;

    DnsBytes instance() const { return dnsName({label, "_googlecast", "_tcp", "local"}); }
    DnsBytes hostName() const { return dnsName({host, "local"}); }
    DnsRecord pointer() const {
        return {dnsName({"_googlecast", "_tcp", "local"}), DNS_PTR, longTtlS, instance(), false};
    }
    DnsRecord service() const {
        return {instance(), DNS_SRV, hostTtlS, srvData(port, hostName()), true};
    }
    DnsRecord words() const { return {instance(), DNS_TXT, longTtlS, txtData(text), true}; }
    DnsRecord where() const {
        const uint32_t ip = satellite::parseIPv4Nbo(address);
        const auto* const bytes = reinterpret_cast<const uint8_t*>(&ip);
        return {hostName(), DNS_A, hostTtlS, {bytes, bytes + sizeof(ip)}, true};
    }
    DnsBytes announcement() const { return dnsPacket({pointer()}, {words(), service(), where()}); }
};

Tv another(const std::string& id, const std::string& name) {
    Tv tv;
    tv.label = "Chromecast-" + id;
    tv.host = "tv-" + id;
    tv.text = {"id=" + id, "fn=" + name, "md=Chromecast", "ca=5"};
    return tv;
}

struct Question {
    TimeMs at = 0; // since the search began
    uint16_t type = 0;
    std::string name;
    size_t known = 0; // devices named in the same packet as known already
};

class Search {
  public:
    explicit Search(bool loopback = false) : directory_(loopback, 7) { directory_.begin(now_); }

    CastDirectory& directory() { return directory_; }
    TimeMs now() const { return now_; }
    void hear(const DnsBytes& packet) { directory_.hear(packet, now_); }
    std::vector<AnnouncedDevice> devices() const { return directory_.devices(); }

    std::string names() const {
        std::string out;
        for (const AnnouncedDevice& device : devices()) out += device.name + ";";
        return out;
    }

    // Wakes when the directory says so for this long, and tells what it asked.
    std::vector<Question> run(TimeMs forMs) {
        std::vector<Question> out;
        const TimeMs end = now_ + forMs;
        int wakes = 0;
        while (directory_.wakeAt() <= end && wakes < 10'000) {
            wakes++;
            now_ = std::max(now_, directory_.wakeAt());
            for (const mdns::Packet& packet : directory_.questions(now_)) read(packet, out);
        }
        EXPECT_TELLING(wakes < 10'000, "it wakes on and on for one moment");
        now_ = end;
        return out;
    }

  private:
    void read(const mdns::Packet& packet, std::vector<Question>& out) const {
        mdns::Header header;
        std::vector<mdns::Question> questions;
        std::vector<mdns::Answer> known;
        EXPECT(mdns::parsePacket(packet.data(), packet.size(), header, questions, known));
        for (const mdns::Question& one : questions) {
            EXPECT(!one.unicastResponse);
            out.push_back({now_ - START, one.type, one.name, known.size()});
        }
    }

    static constexpr TimeMs START = 5'000'000;
    TimeMs now_ = START;
    CastDirectory directory_;
};

std::vector<Question> ofType(const std::vector<Question>& asked, uint16_t type) {
    std::vector<Question> out;
    std::copy_if(asked.begin(), asked.end(), std::back_inserter(out),
                 [&](const Question& one) { return one.type == type; });
    return out;
}

// ---- Who is there -------------------------------------------------------------------

void aRecordedDeviceIsFound() {
    TEST("a device is found in its own words, and one on this PC only when that counts");
    std::ifstream in(std::string(CAST_FIXTURES) + "/test_tv_mdns.bin", std::ios::binary);
    const std::string raw{std::istreambuf_iterator<char>(in), {}};
    const DnsBytes packet(raw.begin(), raw.end());

    Search here(true);
    here.hear(packet);
    const std::vector<AnnouncedDevice> expected = {{"ab1a2ebbfbfd90eb7ba050ca3c6456ac",
                                                    "Test TV",
                                                    "Chromecast",
                                                    {satellite::parseIPv4Nbo("127.0.0.1")},
                                                    8009}};
    EXPECT(here.devices() == expected);

    Search around;
    around.hear(packet);
    EXPECT(around.devices().empty());
}

void aDeviceIsListedOnceAllIsKnown() {
    TEST("a device is listed once all of it is known, and what is missing is asked for");
    const Tv tv;
    const DnsRecord parts[] = {tv.pointer(), tv.service(), tv.words(), tv.where()};
    const std::string instance = "Chromecast-1._googlecast._tcp.local.";
    const struct {
        const char* missing;
        uint16_t type;
        std::string name;
    } rows[] = {{"who it is", DNS_PTR, "_googlecast._tcp.local."},
                {"its port", DNS_SRV, instance},
                {"its words", DNS_TXT, instance},
                {"its address", DNS_A, "tv-1.local."}};
    for (size_t left = 0; left < std::size(rows); left++) {
        std::vector<DnsRecord> told;
        for (size_t i = 0; i < std::size(parts); i++) {
            if (i != left) told.push_back(parts[i]);
        }
        Search search;
        search.hear(dnsPacket(told));
        EXPECT_TELLING(search.devices().empty(), "without " << rows[left].missing);
        const auto asked = search.run(200);
        const bool once = std::count_if(asked.begin(), asked.end(), [&](const Question& one) {
                              return one.type == rows[left].type && one.name == rows[left].name;
                          }) == 1;
        EXPECT_TELLING(once && asked.size() == (left == 0 ? 1U : 2U),
                       "without " << rows[left].missing << ": " << asked.size() << " questions");
        search.hear(tv.announcement());
        EXPECT_TELLING(search.names() == "Living room TV;", rows[left].missing);
    }
}

void missingWordsAreAskedForMoreSeldom() {
    TEST("what stays missing is asked for again, each time after a longer wait");
    Search search;
    const Tv tv;
    search.hear(dnsPacket({tv.pointer(), tv.words(), tv.service()}));
    const auto asked = ofType(search.run(20 * SECOND), DNS_A);
    EXPECT_EQ(asked.size(), 5U); // at 0, 1, 3, 7 and 15 seconds
    TimeMs wait = SECOND;
    for (size_t i = 1; i < asked.size(); i++) {
        EXPECT_EQ(asked[i].at - asked[i - 1].at, wait);
        wait *= 2;
    }
}

void onlyWhatShowsPicturesIsListed() {
    TEST("only a device that says it can show pictures is listed");
    const struct {
        const char* capabilities;
        bool listed;
    } rows[] = {{"ca=5", true},
                {"ca=1", true},
                {"ca=4101", true},
                {"ca=199173", true},
                {"ca=4", false},
                {"ca=36", false}, // a group of speakers
                {"ca=0", false},
                {"ca=", false},
                {"ca", false},
                {"other=5", false},
                {"ca=5x", false},
                {"ca=-1", false},
                {"ca=99999999999999999999", false}};
    for (const auto& row : rows) {
        Search search;
        Tv tv;
        tv.text = {"id=aa01", "fn=Living room TV", row.capabilities};
        search.hear(tv.announcement());
        EXPECT_TELLING(search.devices().size() == (row.listed ? 1U : 0U), row.capabilities);
    }
}

void aSpeakerIsNotAskedWhereItIs() {
    TEST("a device that shows no pictures is not asked for its port and its address");
    Search search;
    Tv speaker;
    speaker.text = {"id=aa01", "fn=Kitchen", "ca=4"};
    search.hear(dnsPacket({speaker.pointer()}, {speaker.words()}));
    const auto asked = search.run(HOUR);
    EXPECT(!asked.empty());
    EXPECT(ofType(asked, DNS_SRV).empty() && ofType(asked, DNS_A).empty());
}

void theWordsAreReadAsTheyAreMeant() {
    TEST("a key is read in any case and the first time it stands, and a name is one line");
    const struct {
        const char* what;
        std::vector<std::string> text;
        const char* listed;
    } rows[] = {
        {"keys in capitals", {"ID=1", "FN=TV", "CA=5"}, "TV;"},
        {"a name twice", {"id=1", "ca=5", "fn=First", "fn=Second"}, "First;"},
        {"an equals sign in the name", {"id=1", "ca=5", "fn=A=B"}, "A=B;"},
        {"a name of several lines", {"id=1", "ca=5", "fn=A\r\nB\tC\x7F"}, "ABC;"},
        {"letters of every length",
         {"id=1", "ca=5", "fn=S\xC3\xA9jour \xE2\x9C\x93 \xF0\x9F\x93\xBA"},
         "S\xC3\xA9jour \xE2\x9C\x93 \xF0\x9F\x93\xBA;"},
        {"bytes that are no letter",
         {"id=1", "ca=5", "fn=\x80T\xFFV\xC3 \xE2\x9C 1\xF0\x9F\x93"},
         "TV  1;"},
        {"letters written too long, halves of a pair and what is past the last one",
         {"id=1", "ca=5", "fn=T\xC0\xAF\xE0\x80\xAF\xED\xA0\x80V\xF4\x90\x80\x80"},
         "TV;"},
        {"control characters of two bytes", {"id=1", "ca=5", "fn=T\xC2\x9B\xC2\x85V"}, "TV;"},
        {"no identifier", {"ca=5", "fn=TV"}, ""},
        {"an empty identifier", {"id=", "ca=5", "fn=TV"}, ""},
        {"no name", {"id=1", "ca=5"}, ""},
        {"a name with nothing to show", {"id=1", "ca=5", "fn=\x01\x02"}, ""},
        {"a value with no key", {"=5", "id=1", "ca=5", "fn=TV"}, "TV;"},
    };
    for (const auto& row : rows) {
        Search search;
        Tv tv;
        tv.text = row.text;
        search.hear(tv.announcement());
        EXPECT_TELLING(search.names() == row.listed, row.what << ": " << search.names());
    }
}

void addressesThatLeadNowhereDoNotCount() {
    TEST("an address that is no device's does not count");
    const struct {
        const char* address;
        bool counts;
        bool countsOnThisPc;
    } rows[] = {{"192.168.1.20", true, true},     {"10.0.0.9", true, true},
                {"169.254.7.1", true, true},      {"127.0.0.1", false, true},
                {"127.5.6.7", false, true},       {"0.0.0.0", false, false},
                {"224.0.0.251", false, false},    {"239.1.2.3", false, false},
                {"255.255.255.255", false, false}};
    for (const auto& row : rows) {
        for (const bool loopback : {false, true}) {
            Search search(loopback);
            Tv tv;
            tv.address = row.address;
            search.hear(tv.announcement());
            const bool counts = loopback ? row.countsOnThisPc : row.counts;
            EXPECT_TELLING(search.devices().size() == (counts ? 1U : 0U),
                           row.address << (loopback ? " with this PC" : ""));
        }
    }
}

void aPortOfNothingDoesNotCount() {
    TEST("a device with no port is not listed");
    Search search;
    Tv tv;
    tv.port = 0;
    search.hear(tv.announcement());
    EXPECT(search.devices().empty());
}

void devicesAreListedByName() {
    TEST("devices are listed by name, and by identifier where two have the same");
    Search search;
    for (const auto& [id, name] : {std::pair{"3", "Bedroom"}, {"2", "TV"}, {"1", "TV"}}) {
        search.hear(another(id, name).announcement());
    }
    std::string ids;
    for (const AnnouncedDevice& device : search.devices()) ids += device.id;
    EXPECT_EQ(ids, std::string("312"));
}

void theFirstWithAnIdentifierKeepsIt() {
    TEST("of two that give the same identifier, the first keeps it until it is gone");
    Search search;
    Tv first = another("1", "First");
    Tv second = another("1", "Second");
    second.label = "Copy";
    second.host = "copy";
    search.hear(first.announcement());
    search.hear(second.announcement());
    EXPECT_EQ(search.names(), std::string("First;"));
    first.longTtlS = 0;
    search.hear(dnsPacket({first.pointer()}));
    search.run(SECOND);
    EXPECT_EQ(search.names(), std::string("Second;"));
}

// ---- For how long -------------------------------------------------------------------

void aDeviceThatLeavesIsGone() {
    TEST("a device that says goodbye is gone a second later, unless it is back by then");
    for (const bool back : {false, true}) {
        Search search;
        Tv tv;
        search.hear(tv.announcement());
        search.run(10 * SECOND);
        Tv leaving = tv;
        leaving.longTtlS = 0;
        search.hear(dnsPacket({leaving.pointer()}));
        search.run(SECOND - 1);
        EXPECT_EQ(search.devices().size(), 1U);
        if (back) search.hear(tv.announcement());
        search.run(1);
        EXPECT_EQ(search.devices().size(), back ? 1U : 0U);
    }
}

void aGoodbyeOfAStrangerSaysNothing() {
    TEST("a goodbye to something unknown leaves nothing behind");
    Search search;
    Tv leaving;
    leaving.longTtlS = 0;
    leaving.hostTtlS = 0;
    search.hear(leaving.announcement());
    EXPECT(search.devices().empty());
    EXPECT(ofType(search.run(500), DNS_SRV).empty());

    // Nor does it get in the way of what else its packet says of a device that is known.
    const Tv tv;
    for (DnsRecord unknown : {tv.words(), tv.service()}) {
        Search known;
        known.hear(dnsPacket({tv.pointer()}));
        const auto& other = unknown.type == DNS_SRV ? tv.words() : tv.service();
        unknown.ttlS = 0;
        known.hear(dnsPacket({unknown, other, tv.where()}));
        EXPECT(known.devices().empty());
        known.hear(tv.announcement());
        EXPECT_EQ(known.names(), std::string("Living room TV;"));
    }
}

void noDeviceIsTheOnlyOne() {
    TEST("a device that claims the list of all devices for itself does not empty it");
    Search search;
    search.hear(Tv().announcement());
    search.run(10 * SECOND);
    const Tv tv = another("b", "Bedroom TV");
    DnsRecord claim = tv.pointer();
    claim.unique = true;
    search.hear(dnsPacket({claim}, {tv.words(), tv.service(), tv.where()}));
    search.run(10 * SECOND);
    EXPECT_EQ(search.names(), std::string("Bedroom TV;Living room TV;"));
}

void recordsEndWithTheirTime() {
    TEST("a device nobody hears of again is gone when its records end, after four questions");
    Search search;
    const Tv tv; // its port and address hold for 120 s
    search.hear(tv.announcement());
    const auto asked = search.run(120 * SECOND - 1);
    EXPECT_EQ(search.devices().size(), 1U);
    for (const uint16_t type : {DNS_SRV, DNS_A}) {
        const auto renewals = ofType(asked, type);
        EXPECT_EQ(renewals.size(), 4U);
        for (size_t i = 0; i < renewals.size(); i++) {
            // At 80, 85, 90 and 95 % of their time, and up to 2 % later.
            const TimeMs due = (80 + (5 * static_cast<TimeMs>(i))) * 1200;
            EXPECT_TELLING(renewals[i].at >= due && renewals[i].at <= due + 2400,
                           "question " << i << " at " << renewals[i].at << " ms");
        }
    }
    search.run(1);
    EXPECT(search.devices().empty());
}

void anAnswerRenewsARecord() {
    TEST("a device that answers stays, for as long as it does");
    Search search;
    const Tv tv;
    search.hear(tv.announcement());
    for (int i = 0; i < 20; i++) {
        search.run(100 * SECOND);
        search.hear(dnsPacket({tv.service()}, {tv.where()}));
        EXPECT_EQ(search.devices().size(), 1U);
    }
}

void noRecordHoldsForever() {
    TEST("no record holds for longer than an hour and a quarter, whatever it says");
    Search search;
    Tv tv;
    tv.longTtlS = 0xFFFFFFFF;
    tv.hostTtlS = 0xFFFFFFFF;
    search.hear(tv.announcement());
    search.run(4500 * SECOND - 1);
    EXPECT_EQ(search.devices().size(), 1U);
    search.run(1);
    EXPECT(search.devices().empty());
}

void aNewSayingReplacesTheOld() {
    TEST("what a device says anew replaces what it said before");
    Search search;
    Tv tv;
    search.hear(tv.announcement());
    search.run(5 * SECOND);
    tv.text[1] = "fn=Den TV";
    tv.address = "192.168.1.77";
    search.hear(dnsPacket({tv.words(), tv.where()}));
    EXPECT_EQ(search.names(), std::string("Den TV;"));
    const auto addresses = [&] {
        const auto devices = search.devices();
        std::string out;
        for (const AnnouncedDevice& device : devices) {
            for (const uint32_t ip : device.addresses) out += satellite::formatIPv4Nbo(ip) + ";";
        }
        return out;
    };
    // The one heard last comes first, and the old one has a second to be said again.
    EXPECT_EQ(addresses(), std::string("192.168.1.77;192.168.1.20;"));
    search.run(SECOND);
    EXPECT_EQ(addresses(), std::string("192.168.1.77;"));

    Tv both = tv;
    both.address = "10.0.0.7";
    search.hear(dnsPacket({tv.where(), both.where()}));
    search.run(10 * SECOND);
    EXPECT_EQ(addresses(), std::string("192.168.1.77;10.0.0.7;"));
}

void aNewSearchKeepsWhatAnswers() {
    TEST("a new search keeps what was known for five seconds, and longer once it is heard");
    Search search;
    const Tv gone = another("1", "Gone");
    const Tv there = another("2", "There");
    search.hear(gone.announcement());
    search.hear(there.announcement());
    search.run(20 * SECOND);
    search.directory().begin(search.now());
    EXPECT_EQ(search.names(), std::string("Gone;There;"));
    search.run(200);
    search.hear(there.announcement());
    search.run(5 * SECOND - 201);
    EXPECT_EQ(search.names(), std::string("Gone;There;"));
    search.run(1);
    EXPECT_EQ(search.names(), std::string("There;"));
}

// ---- What is asked ------------------------------------------------------------------

void nobodyLooksAnyMore() {
    TEST("once nobody looks nothing is asked, and what is known holds to its end and no longer");
    Search search;
    const Tv tv; // where it is holds for two minutes, and what it is for longer
    search.hear(tv.announcement());
    search.run(5 * SECOND);
    search.directory().rest();
    EXPECT(search.run(110 * SECOND).empty());
    EXPECT_EQ(search.names(), std::string("Living room TV;"));
    EXPECT(search.run(10 * SECOND).empty());
    EXPECT(search.devices().empty());

    TEST("and once nothing is known, there is nothing to wake for");
    EXPECT(search.run(2 * HOUR).empty());
    EXPECT_EQ(search.directory().wakeAt(), satellite::cast::NEVER);

    TEST("until somebody looks again");
    search.directory().begin(search.now());
    EXPECT(search.run(SECOND).size() == 1);

    TEST("a search that never began asks nothing either");
    CastDirectory quiet(false, 7);
    EXPECT_EQ(quiet.wakeAt(), satellite::cast::NEVER);
    EXPECT(quiet.questions(5 * SECOND).empty());
}

void theServiceIsAskedForEverMoreSeldom() {
    TEST("who is there is asked at once, and then ever more seldom, down to once an hour");
    Search search;
    const auto asked = search.run(5 * HOUR);
    EXPECT_TELLING(!asked.empty() && asked[0].at >= 20 && asked[0].at <= 120,
                   (asked.empty() ? -1 : asked[0].at));
    TimeMs wait = SECOND;
    for (size_t i = 1; i < asked.size(); i++) {
        EXPECT_EQ(asked[i].at - asked[i - 1].at, wait);
        EXPECT(asked[i].type == DNS_PTR && asked[i].name == "_googlecast._tcp.local.");
        wait = std::min(wait * 2, HOUR);
    }
    EXPECT_EQ(asked.size(), 16U); // twelve that double, and then the hours

    search.directory().lookAgain(search.now());
    const TimeMs before = asked.empty() ? 0 : asked.back().at;
    const auto again = search.run(2 * SECOND);
    EXPECT(again.size() == 2 && again[0].at > before && again[1].at - again[0].at == SECOND);
}

void theKnownAreNamed() {
    TEST("a question names those known, until half their time is gone");
    Search search;
    Tv tv;
    tv.longTtlS = 60;
    search.hear(tv.announcement());
    const auto asked = ofType(search.run(47 * SECOND), DNS_PTR);
    EXPECT_EQ(asked.size(), 6U); // at 0, 1, 3, 7, 15 and 31 seconds
    for (const Question& one : asked) {
        EXPECT_TELLING(one.known == (one.at <= 30 * SECOND ? 1U : 0U),
                       "at " << one.at << " ms: " << one.known);
    }
}

void aPointerIsRenewedByAskingWhoIsThere() {
    TEST("the word that a device exists is renewed by asking who is there");
    Search search;
    Tv tv;
    tv.longTtlS = 1000;
    search.hear(tv.announcement());
    const auto asked = ofType(search.run(1000 * SECOND - 1), DNS_PTR);
    size_t late = 0;
    for (const Question& one : asked) {
        const bool renewal = one.at >= 800 * SECOND;
        EXPECT(!renewal || one.known == 0);
        late += renewal ? 1 : 0;
    }
    EXPECT_EQ(late, 4U);
}

// ---- What a stranger may send -------------------------------------------------------

void aFloodStaysSmall() {
    TEST("ten thousand devices are not kept, and what is known stays");
    // With one more address of the first, the limit falls on another record of the last.
    for (const auto& [addresses, others] : {std::pair(1, 10'000), {2, 200}, {3, 200}, {4, 200}}) {
        Search search;
        Tv first;
        for (int i = 0; i < addresses; i++) {
            first.address = "192.168.1." + std::to_string(20 + i);
            search.hear(first.announcement());
        }
        for (int i = 0; i < others; i++) {
            search.hear(another(std::to_string(i), "Junk").announcement());
        }
        const auto devices = search.devices();
        EXPECT_TELLING(devices.size() <= 128, devices.size());
        EXPECT(std::any_of(devices.begin(), devices.end(), [](const AnnouncedDevice& one) {
            return one.name == "Living room TV";
        }));
    }
}

void whatIsNoAnswerChangesNothing() {
    TEST("questions of others, other services and noise change nothing");
    Search search;
    const Tv tv;
    search.hear(dnsPacket({tv.pointer()}, {tv.words(), tv.service(), tv.where()}, 0));
    search.hear({1, 2, 3});
    search.hear({});
    DnsRecord printer = tv.pointer();
    printer.name = dnsName({"_ipp", "_tcp", "local"});
    DnsRecord strange = tv.pointer();
    strange.data = dnsName({"a", "_ipp", "_tcp", "local"});
    search.hear(dnsPacket({printer, strange}, {tv.words(), tv.service(), tv.where()}));
    EXPECT(search.devices().empty());
    const auto asked = search.run(500);
    EXPECT(asked.size() == 1 && asked[0].type == DNS_PTR);
}

// Pieces, goodbyes and what belongs to another: a few devices that no two packets agree on.
DnsBytes anything(std::minstd_rand& random) {
    const auto draw = [&random](size_t below) { return static_cast<size_t>(random() % below); };
    constexpr uint32_t TIMES[] = {0, 0, 1, 120, 4500, 0xFFFFFFFF};
    std::vector<DnsRecord> answers;
    std::vector<DnsRecord> additionals;
    for (size_t left = 1 + draw(5); left > 0; left--) {
        Tv tv;
        tv.label = "TV-" + std::to_string(draw(3));
        tv.host = "host-" + std::to_string(draw(3));
        tv.text = {"id=" + std::to_string(draw(3)), "fn=Junk", "ca=" + std::to_string(3 + draw(3))};
        tv.address = "192.168.1." + std::to_string(100 + draw(3));
        const DnsRecord any[] = {tv.pointer(), tv.words(), tv.service(), tv.where()};
        DnsRecord record = any[draw(std::size(any))];
        record.ttlS = TIMES[draw(std::size(TIMES))];
        record.unique = draw(2) == 0;
        (draw(2) == 0 ? answers : additionals).push_back(record);
    }
    return dnsPacket(answers, additionals);
}

void whateverIsSaidTheListIsRight() {
    TEST("whatever others say, one that announces itself is listed, and all are forgotten in time");
    constexpr uint32_t WALKS = 200;
    constexpr int PACKETS = 40;
    for (uint32_t seed = 1; seed <= WALKS; seed++) {
        std::minstd_rand random(seed);
        Search search;
        for (int i = 0; i < PACKETS; i++) {
            search.hear(anything(random));
            const TimeMs most = random() % 4 == 0 ? 100 * SECOND : 100;
            search.run(1 + (random() % most));
            EXPECT(search.devices().size() <= 3);
        }
        search.hear(Tv().announcement());
        const std::string names = search.names();
        EXPECT_TELLING(names.find("Living room TV;") != std::string::npos,
                       "after walk " << seed << ": " << names);
        search.directory().rest();
        search.run(HOUR + (HOUR / 4));
        EXPECT_TELLING(search.directory().wakeAt() == satellite::cast::NEVER &&
                           search.devices().empty(),
                       "after walk " << seed << ": " << search.names());
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_directory", [] {
        aRecordedDeviceIsFound();
        aDeviceIsListedOnceAllIsKnown();
        missingWordsAreAskedForMoreSeldom();
        onlyWhatShowsPicturesIsListed();
        aSpeakerIsNotAskedWhereItIs();
        theWordsAreReadAsTheyAreMeant();
        addressesThatLeadNowhereDoNotCount();
        aPortOfNothingDoesNotCount();
        devicesAreListedByName();
        theFirstWithAnIdentifierKeepsIt();
        aDeviceThatLeavesIsGone();
        aGoodbyeOfAStrangerSaysNothing();
        noDeviceIsTheOnlyOne();
        recordsEndWithTheirTime();
        anAnswerRenewsARecord();
        noRecordHoldsForever();
        aNewSayingReplacesTheOld();
        aNewSearchKeepsWhatAnswers();
        nobodyLooksAnyMore();
        theServiceIsAskedForEverMoreSeldom();
        theKnownAreNamed();
        aPointerIsRenewedByAskingWhoIsThere();
        aFloodStaysSmall();
        whatIsNoAnswerChangesNothing();
        whateverIsSaidTheListIsRight();
    });
}
