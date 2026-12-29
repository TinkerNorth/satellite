// SPDX-License-Identifier: LGPL-3.0-or-later
// Cross-repository Protocol v7 binary wire golden hex vectors (01-cross-plan-reconciliation §1.5.A)
// and canonical 64-bit FNV-1a ASCII-only fallback art hash golden vectors (§1.3).
#include "core/bits.h"
#include "core/byte_order.h"
#include "core/screen/media_wire.h"
#include "core/types.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr uint64_t fnv1a64AppId(std::string_view utf8) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (const char ch : utf8) {
        const auto c = static_cast<unsigned char>(ch);
        const uint8_t b =
            (c >= 0x41U && c <= 0x5AU) ? static_cast<uint8_t>(c | 0x20U) : static_cast<uint8_t>(c);
        h ^= b;
        h *= 0x00000100000001B3ULL;
    }
    return h;
}

int hexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::vector<uint8_t> fromHex(std::string_view hex) {
    std::string compact;
    compact.reserve(hex.size());
    for (const char c : hex) {
        if (c != ' ') compact.push_back(c);
    }
    EXPECT_EQ(compact.size() % 2U, 0U);
    std::vector<uint8_t> out(compact.size() / 2U);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hexNibble(compact[i * 2U]);
        const int lo = hexNibble(compact[i * 2U + 1U]);
        EXPECT(hi >= 0 && lo >= 0);
        out[i] =
            static_cast<uint8_t>((static_cast<unsigned>(hi) << 4U) | static_cast<unsigned>(lo));
    }
    return out;
}

} // namespace

static void test_protocol7_input_golden_vectors() {
    TEST("Protocol v7 golden vectors: 0x0019..0x0020 exact binary decode parity");

    // 1. 0x0019 MSG_KEYBOARD (14 B)
    {
        const auto wire = fromHex("00 19 00 0A  06 00 01 01 2A 00 04 03 02 01");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_KEYBOARD);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 10U);
        const KeyboardReport r = decodeKeyboardReport(wire.data() + 4);
        EXPECT_EQ(r.hidUsage, 0x0006U);
        EXPECT_EQ(r.flags, KEYBOARD_FLAG_DOWN);
        EXPECT_EQ(r.modifiers, 0x01U);
        EXPECT_EQ(r.seq, 0x002AU);
        EXPECT_EQ(r.eventTimeUs, 0x01020304U);
    }

    // 2. 0x001A MSG_TEXT (10 B)
    {
        const auto wire = fromHex("00 1A 00 06  07 00 02 00 48 69");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_TEXT);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 6U);
        const uint8_t* p = wire.data() + 4;
        TextReport r{};
        r.seq = satellite::readLE16(p + 0);
        r.utf8Len = satellite::readLE16(p + 2);
        std::memcpy(r.utf8.data(), p + 4, r.utf8Len);
        EXPECT_EQ(r.seq, 7U);
        EXPECT_EQ(r.utf8Len, 2U);
        EXPECT_EQ(std::string(r.text()), std::string("Hi"));
    }

    // 3. 0x001B MSG_POINTER_ABS (20 B)
    {
        const auto wire = fromHex("00 1B 00 10  00 80 00 40 01 07 88 FF 3C 00 05 00 A0 86 01 00");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_POINTER_ABS);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 16U);
        const PointerAbsReport r = decodePointerAbsReport(wire.data() + 4);
        EXPECT_EQ(r.xNorm, 0x8000U);
        EXPECT_EQ(r.yNorm, 0x4000U);
        EXPECT(r.buttons.left && !r.buttons.right && !r.buttons.middle);
        EXPECT_EQ(r.flags, 0x07U);
        EXPECT_EQ(r.wheelV, -120);
        EXPECT_EQ(r.wheelH, 60);
        EXPECT_EQ(r.seq, 5U);
        EXPECT_EQ(r.eventTimeUs, 100000U);
    }

    // 4. 0x001C MSG_POINTER_REL (18 B)
    {
        const auto wire = fromHex("00 1C 00 0E  F1 FF 18 00 02 03 78 00 C4 FF 40 42 0F 00");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_POINTER_REL);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 14U);
        const PointerRelReport r = decodePointerRelReport(wire.data() + 4);
        EXPECT_EQ(r.dx, -15);
        EXPECT_EQ(r.dy, 24);
        EXPECT(!r.buttons.left && r.buttons.right && !r.buttons.middle);
        EXPECT_EQ(r.flags, 0x03U);
        EXPECT_EQ(r.wheelV, 120);
        EXPECT_EQ(r.wheelH, -60);
        EXPECT_EQ(r.eventTimeUs, 1000000U);
    }

    // 5. 0x001D MSG_TOUCH (22 B)
    {
        const auto wire =
            fromHex("00 1D 00 12  01 00 00 00 01 00 00 00 01 FF 00 40 00 80 FF FF 14 00");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_TOUCH);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 18U);
        const TouchReport r = decodeTouchReport(wire.data() + 4, 18U);
        EXPECT_EQ(r.contactCount, 1U);
        EXPECT_EQ(r.points[0].pointerId, 1U);
        EXPECT_EQ(r.points[0].eventType, 1U); // down
        EXPECT_EQ(r.points[0].rotationDeg, 0xFFU);
        EXPECT_EQ(r.points[0].xNorm, 0x4000U);
        EXPECT_EQ(r.points[0].yNorm, 0x8000U);
        EXPECT_EQ(r.points[0].pressure, 0xFFFFU);
        EXPECT_EQ(r.points[0].contactRadius, 20U);
    }

    // 6. 0x001E MSG_PEN (22 B)
    {
        const auto wire =
            fromHex("00 1E 00 12  02 11 00 20 00 60 00 80 E2 FF 2D 00 B4 00 E8 03 00 00");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_PEN);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 18U);
        const PenReport r = decodePenReport(wire.data() + 4);
        EXPECT_EQ(r.eventType, 2U);
        EXPECT_EQ(r.toolAndBtns, 0x11U);
        EXPECT_EQ(r.xNorm, 0x2000U);
        EXPECT_EQ(r.yNorm, 0x6000U);
        EXPECT_EQ(r.pressure, 0x8000U);
        EXPECT_EQ(r.tiltXDeg, -30);
        EXPECT_EQ(r.tiltYDeg, 45);
        EXPECT_EQ(r.rotationDeg, 180U);
        EXPECT_EQ(r.eventTimeUs, 1000U);
    }

    // 7. 0x001F MSG_CLIPBOARD (16 B)
    {
        const auto wire = fromHex("00 1F 00 0C  11 22 33 44 00 00 00 01 00 00 4F 4B");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_CLIPBOARD);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 12U);
        const uint8_t* p = wire.data() + 4;
        ClipboardMessage m{};
        m.transferId = satellite::readBE32(p + 0);
        m.chunkIdx = satellite::readBE16(p + 4);
        m.chunkTotal = satellite::readBE16(p + 6);
        m.flags = p[8];
        m.mimeType = p[9];
        m.utf8Len = 2U;
        std::memcpy(m.utf8Chunk.data(), p + 10, 2U);
        EXPECT_EQ(m.transferId, 0x11223344U);
        EXPECT_EQ(m.chunkIdx, 0U);
        EXPECT_EQ(m.chunkTotal, 1U);
        EXPECT_EQ(m.flags, 0U);
        EXPECT_EQ(m.mimeType, 0U);
        EXPECT_EQ(std::string(m.chunk()), std::string("OK"));
    }

    // 8. 0x0020 MSG_SESSION_MODE (12 B)
    {
        const auto wire = fromHex("00 20 00 08  01 02 00 03 00 00 00 2A");
        EXPECT_EQ(satellite::readBE16(wire.data()), MSG_SESSION_MODE);
        EXPECT_EQ(satellite::readBE16(wire.data() + 2), 8U);
        const SessionModeMessage m = decodeSessionModeMessage(wire.data() + 4);
        EXPECT_EQ(m.mode, SESSION_MODE_GAME);
        EXPECT_EQ(m.reason, SESSION_MODE_REASON_GAME_LAUNCHED);
        EXPECT_EQ(m.flags, static_cast<uint16_t>(SESSION_MODE_FLAG_CURSOR_SEPARATE |
                                                 SESSION_MODE_FLAG_HDR_ACTIVE));
        EXPECT_EQ(m.screenEpoch, 42U);
    }
}

static void test_cursor_channel_golden_vectors() {
    using namespace satellite::screen;
    TEST("Protocol v7 golden vectors: MediaKind::Cursor 0x07 Pos / Std / Shape exact wire match");

    std::array<uint8_t, 64> buf{};

    // 9. Cursor Pos (12 B)
    {
        CursorHeader hdr{};
        hdr.flags = CURSOR_FLAG_VISIBLE;
        hdr.shapeGen = 3U;
        hdr.x = 960;
        hdr.y = 540;
        const size_t n = encodeCursor(hdr, {}, buf);
        EXPECT_EQ(n, 12U);
        const auto expected = fromHex("07 01 00 03 03 C0 02 1C 00 00 00 00");
        EXPECT(std::equal(expected.begin(), expected.end(), buf.begin()));
        const auto decoded = decodeCursor(std::span<const uint8_t>(buf.data(), n));
        EXPECT(decoded.has_value());
        if (decoded) {
            EXPECT_EQ(decoded->header.x, 960);
            EXPECT_EQ(decoded->header.y, 540);
        }
    }

    // 10. Cursor Std (13 B)
    {
        CursorHeader hdr{};
        hdr.flags = CURSOR_FLAG_VISIBLE | CURSOR_FLAG_STANDARD_SHAPE;
        hdr.shapeGen = 4U;
        hdr.x = -10;
        hdr.y = 20;
        hdr.hotspotX = 4U;
        hdr.hotspotY = 8U;
        hdr.standardShapeId = 2U;
        const size_t n = encodeCursor(hdr, {}, buf);
        EXPECT_EQ(n, 13U);
        const auto expected = fromHex("07 05 00 04 FF F6 00 14 00 04 00 08 02");
        EXPECT(std::equal(expected.begin(), expected.end(), buf.begin()));
        const auto decoded = decodeCursor(std::span<const uint8_t>(buf.data(), n));
        EXPECT(decoded.has_value());
        if (decoded) EXPECT_EQ(decoded->header.standardShapeId, 2U);
    }

    // 11. Cursor Shape (22 B)
    {
        const std::array<uint8_t, 4> px{0x4FU, 0xE3U, 0xFFU, 0xFFU};
        CursorHeader hdr{};
        hdr.flags = CURSOR_FLAG_VISIBLE | CURSOR_FLAG_HAS_SHAPE;
        hdr.shapeGen = 5U;
        hdr.x = 100;
        hdr.y = 200;
        hdr.width = 1U;
        hdr.height = 1U;
        hdr.chunkIdx = 0U;
        hdr.chunkTotal = 1U;
        const size_t n = encodeCursor(hdr, px, buf);
        EXPECT_EQ(n, 22U);
        const auto expected =
            fromHex("07 03 00 05 00 64 00 C8 00 00 00 00 00 01 00 01 00 01 4F E3 FF FF");
        EXPECT(std::equal(expected.begin(), expected.end(), buf.begin()));
        const auto decoded = decodeCursor(std::span<const uint8_t>(buf.data(), n));
        EXPECT(decoded.has_value());
        if (decoded) EXPECT_EQ(decoded->shapeChunk.size(), 4U);
    }
}

static void test_fnv1a64_fallback_art_golden_vectors() {
    TEST("Canonical 64-bit FNV-1a fallback art hash: all 12 cross-repo golden vectors");
    struct Vec {
        const char* appId;
        uint64_t hash;
        int bucket;
    };
    const std::array<Vec, 12> vecs{{
        {"", 0xCBF29CE484222325ULL, 5},
        {"gog:1207658924", 0x2A6EE0DF6C7A2C00ULL, 0},
        {"steam:1245620", 0xDA4A749B03C56EC1ULL, 1},
        {"STEAM:1245620", 0xDA4A749B03C56EC1ULL, 1},
        {"ubisoft:5059", 0xC0DB1C8A839462B2ULL, 2},
        {"desktop", 0xE177654E8AEB6B13ULL, 3},
        {"steam:367520", 0x3616057905AEDAE4ULL, 4},
        {"steam:1145360", 0xF17B41CA03D5C1A5ULL, 5},
        {"playnite:00000000-0000-0000-0000-000000000001", 0x96826A60CBF7B43EULL, 6},
        {"steam:1091500", 0xCC2076BA6F0BF68FULL, 7},
        {"app:\xC3\x9C"
         "ber-Spiel",
         0xE53344991DC47318ULL, 0},
        {"app:\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0",
         0x526490D0A52B1D5FULL, 7},
    }};
    for (const Vec& v : vecs) {
        const uint64_t h = fnv1a64AppId(v.appId);
        EXPECT_EQ(h, v.hash);
        EXPECT_EQ(static_cast<int>(h & 7ULL), v.bucket);
    }
}

int main() {
    return satellite::test::runMain("test_protocol7_golden_vectors", []() {
        test_protocol7_input_golden_vectors();
        test_cursor_channel_golden_vectors();
        test_fnv1a64_fallback_art_golden_vectors();
    });
}
