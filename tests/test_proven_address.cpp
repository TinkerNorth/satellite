// SPDX-License-Identifier: LGPL-3.0-or-later
// Where a stream may send: every rule of the contract's "The proven address", on a fake
// clock, and a sender who tries to be sent more than it sent.
#include "core/screen/proven_address.h"
#include "test_util.h"

#include <map>
#include <utility>

using namespace satellite::screen;

namespace {

constexpr uint64_t MS = 1'000;
constexpr uint64_t SECOND = 1'000 * MS;
constexpr size_t PING_DATAGRAM = MEDIA_OVERHEAD_BYTES + PING_BYTES;
constexpr MediaAddress PUT_FROM{0x0100007F, 4000};
constexpr MediaAddress MOVED{0x0200007F, 4001};
constexpr MediaAddress THIRD{0x0300007F, 4002};

ProbeMessage probe(uint16_t id) {
    ProbeMessage out;
    out.probeId = id;
    out.token[0] = static_cast<uint8_t>(id >> 8U);
    out.token[1] = static_cast<uint8_t>(id);
    out.token[7] = 0xA5;
    return out;
}

ProbeAckMessage answer(uint16_t id, uint16_t bytes = UNPADDED_PROBE_BYTES) {
    return {id, bytes, probe(id).token};
}

ProvenAddress provenAt(const MediaAddress& address, uint64_t nowUs) {
    ProvenAddress out(address);
    out.onProbeSent(address, probe(9999), UNPADDED_PROBE_BYTES, nowUs);
    EXPECT(out.onProbeAck(address, answer(9999), nowUs).has_value());
    return out;
}

void testOpening() {
    TEST("nothing is proven by the PUT, nor by a datagram: only by a token");
    ProvenAddress where(PUT_FROM);
    EXPECT(!where.proven());
    where.onProbeSent(PUT_FROM, probe(1), UNPADDED_PROBE_BYTES, 0);
    where.onDatagram(PUT_FROM, PING_DATAGRAM, 5 * MS);
    EXPECT(!where.proven());
    EXPECT(!where.onProbeAck(PUT_FROM, answer(2), 10 * MS));
    EXPECT(!where.proven());
    const auto proof = where.onProbeAck(PUT_FROM, answer(1), 10 * MS);
    EXPECT(proof && proof->moved && proof->probeId == 1 && proof->tookUs == 10 * MS);
    EXPECT(where.proven() == PUT_FROM);
}

void testToken() {
    TEST("a token is taken once");
    ProvenAddress once(PUT_FROM);
    once.onProbeSent(PUT_FROM, probe(1), UNPADDED_PROBE_BYTES, 0);
    EXPECT(once.onProbeAck(PUT_FROM, answer(1), MS).has_value());
    EXPECT(!once.onProbeAck(PUT_FROM, answer(1), 2 * MS));

    TEST("a token is taken only from the address it was sent to");
    ProvenAddress strict(PUT_FROM);
    strict.onProbeSent(PUT_FROM, probe(1), UNPADDED_PROBE_BYTES, 0);
    EXPECT(!strict.onProbeAck(THIRD, answer(1), MS));
    EXPECT(!strict.onProbeAck({PUT_FROM.ipv4, 4009}, answer(1), MS));
    EXPECT(!strict.proven());
    EXPECT(strict.onProbeAck(PUT_FROM, answer(1), 2 * MS).has_value());

    TEST("a token is taken for two seconds and no longer");
    ProvenAddress late(PUT_FROM);
    late.onProbeSent(PUT_FROM, probe(1), UNPADDED_PROBE_BYTES, 0);
    late.onProbeSent(PUT_FROM, probe(2), UNPADDED_PROBE_BYTES, MS);
    EXPECT(!late.onProbeAck(PUT_FROM, answer(1), 2 * SECOND + 1));
    EXPECT(late.onProbeAck(PUT_FROM, answer(2), 2 * SECOND + MS).has_value());

    TEST("every PROBE of the last two seconds can still be answered");
    ProvenAddress busy(PUT_FROM);
    uint16_t id = 0;
    std::map<uint16_t, std::pair<MediaAddress, uint64_t>> open;
    const auto send = [&](const MediaAddress& to, uint64_t nowUs) {
        busy.onProbeSent(to, probe(++id), UNPADDED_PROBE_BYTES, nowUs);
        open[id] = {to, nowUs};
    };
    uint64_t now = 0;
    for (; now <= 5 * SECOND; now += 10 * MS) {
        if (now % (50 * MS) == 0) send(PUT_FROM, now);
        if (busy.onDatagram(MOVED, PING_DATAGRAM, now)) send(MOVED, now);
    }
    now -= 10 * MS;
    int answered = 0;
    for (const auto& [number, sent] : open) {
        if (now - sent.second > 2 * SECOND) continue;
        EXPECT(busy.onProbeAck(sent.first, answer(number), now).has_value());
        answered++;
    }
    EXPECT(answered >= 80);

    TEST("an answer never tells of more bytes than the PROBE had");
    ProvenAddress sizes(PUT_FROM);
    sizes.onProbeSent(PUT_FROM, probe(1), UNPADDED_PROBE_BYTES, 0);
    sizes.onProbeSent(PUT_FROM, probe(2), 1472, 0);
    sizes.onProbeSent(PUT_FROM, probe(3), 1472, 0);
    const auto told = [&sizes](uint16_t probeId, uint16_t arrived) {
        const auto proof = sizes.onProbeAck(PUT_FROM, answer(probeId, arrived), MS);
        return proof ? int{proof->datagramBytes} : -1;
    };
    EXPECT_EQ(told(1, 1472), 40);
    EXPECT_EQ(told(2, 1472), 1472);
    EXPECT_EQ(told(3, 1300), 1300);
}

void testMoving() {
    TEST("a viewer whose address changes is followed after its answer, and not before");
    ProvenAddress where = provenAt(PUT_FROM, 0);
    EXPECT(!where.onDatagram(PUT_FROM, PING_DATAGRAM, MS));
    EXPECT(where.onDatagram(MOVED, PING_DATAGRAM, 100 * MS));
    where.onProbeSent(MOVED, probe(1), UNPADDED_PROBE_BYTES, 100 * MS);
    EXPECT(where.proven() == PUT_FROM);
    const auto proof = where.onProbeAck(MOVED, answer(1), 130 * MS);
    EXPECT(proof && proof->moved);
    EXPECT(where.proven() == MOVED);

    TEST("a datagram from a third address does not move the stream");
    EXPECT(where.onDatagram(THIRD, 1000, 300 * MS));
    where.onProbeSent(THIRD, probe(2), UNPADDED_PROBE_BYTES, 300 * MS);
    EXPECT(where.proven() == MOVED);
    // The viewer opened what a third address was sent and answers from its own.
    EXPECT(!where.onProbeAck(MOVED, answer(2), 310 * MS));
    EXPECT(where.proven() == MOVED);

    TEST("an answer from the proven address moves nothing");
    where.onProbeSent(MOVED, probe(3), 1472, 400 * MS);
    const auto same = where.onProbeAck(MOVED, answer(3, 1472), 410 * MS);
    EXPECT(same && !same->moved);
}

void testNeverMoreThanCame() {
    TEST("no address is sent more bytes than came from it, whatever arrives");
    satellite::test::SplitMix64 random{0xADD2};
    ProvenAddress where = provenAt(PUT_FROM, 0);
    std::map<uint16_t, std::pair<uint64_t, uint64_t>> bytes; // by port: came, went
    uint64_t now = 0;
    uint64_t probes = 0;
    for (int i = 0; i < 100'000; i++) {
        now += random() % (20 * MS);
        const MediaAddress from{0x0400007F, static_cast<uint16_t>(1 + random() % 3)};
        const size_t size = MEDIA_OVERHEAD_BYTES + 1 + random() % 40;
        auto& [came, went] = bytes[from.port];
        came += size;
        if (!where.onDatagram(from, size, now)) continue;
        went += UNPADDED_PROBE_BYTES;
        probes++;
        EXPECT(went <= came);
    }
    EXPECT(probes > 1000);
    EXPECT(probes <= now / ProvenAddress::PROBE_EVERY_US + 1);

    TEST("a datagram smaller than a PROBE is not answered by one");
    ProvenAddress small = provenAt(PUT_FROM, 0);
    EXPECT(!small.onDatagram(THIRD, UNPADDED_PROBE_BYTES - 1, SECOND));
    EXPECT(small.onDatagram(THIRD, UNPADDED_PROBE_BYTES - 1, SECOND + 1));
}

} // namespace

int main() {
    return satellite::test::runMain("test_proven_address", [] {
        testOpening();
        testToken();
        testMoving();
        testNeverMoreThanCame();
    });
}
