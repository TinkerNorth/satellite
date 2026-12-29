// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/satdisplay_frame_page.h"
#include "core/screen/satdisplay_protocol.h"
#include "test_util.h"

#include "../drivers/satdisplay/core/edid.h"
#include "../drivers/satdisplay/core/lease_book.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <numeric>

using namespace satdisplay;

static uint8_t edidBlockChecksum(const uint8_t* block) noexcept {
    uint32_t sum = 0;
    for (size_t i = 0; i < 128; ++i) sum += block[i];
    return static_cast<uint8_t>(sum & 0xFFU);
}

static void test_protocol_v12_layout_and_validation() {
    TEST("satdisplay protocol v1.2: exact ABI sizes, MAX_DISPLAYS=8, HDR10 flags validation");
    EXPECT_EQ(PROTOCOL_MAJOR, 1U);
    EXPECT_EQ(PROTOCOL_MINOR, 2U);
    EXPECT_EQ(MAX_DISPLAYS, 8U);
    EXPECT_EQ(sizeof(QueryReply), 352U);
    EXPECT_EQ(sizeof(FrameSlot), 40U);
    EXPECT_EQ(sizeof(FramePage), 216U);

    CreateRequest req{};
    req.api = API_NAMESPACE;
    req.leaseId = 1ULL;
    req.displayId = 0x1122334455667788ULL;
    req.capability[0] = 0xA5U;
    req.leaseTimeoutMs = 15'000U;
    req.flags = CREATE_FLAG_HDR10 | CREATE_FLAG_WIDE_COLOR;
    req.widthMillimetres = DEFAULT_WIDTH_MILLIMETRES;
    req.heightMillimetres = DEFAULT_HEIGHT_MILLIMETRES;
    const std::string_view label = "SatDisplay1";
    std::copy(label.begin(), label.end(), req.name.begin());
    req.modeCount = 1U;
    req.modes[0] = WireMode{3840U, 2160U, 120'000U};
    EXPECT_EQ(validate(req), Invalid::None);

    // Unknown flag bit rejected cleanly.
    req.flags = 1U << 31U;
    EXPECT_EQ(validate(req), Invalid::Flags);

    // Legacy v1.1 CreateRequest (flags=0) stays accepted.
    req.flags = 0U;
    EXPECT_EQ(validate(req), Invalid::None);
}

static void test_edid_sdr_and_hdr10_cta861() {
    TEST("satdisplay EDID: valid 256-byte checksums + CTA-861 HDR10 & BT.2020 blocks when enabled");
    EdidOptions sdrOpt;
    sdrOpt.identity = EdidIdentity{{'S', 'A', 'T'}, 0x0001U, 1U};
    sdrOpt.width = 1920;
    sdrOpt.height = 1080;
    sdrOpt.refreshMillihertz = 60'000;
    sdrOpt.widthMillimetres = 527;
    sdrOpt.heightMillimetres = 296;
    sdrOpt.name = "SatDisplay";
    sdrOpt.hdr10 = false;
    const auto sdrEdid = buildEdid(sdrOpt);
    EXPECT_EQ(sdrEdid.size(), EDID_BYTES);
    EXPECT_EQ(edidBlockChecksum(sdrEdid.data()), 0U);
    EXPECT_EQ(edidBlockChecksum(sdrEdid.data() + 128), 0U);

    EdidOptions hdrOpt = sdrOpt;
    hdrOpt.width = 3840;
    hdrOpt.height = 2160;
    hdrOpt.refreshMillihertz = 120'000;
    hdrOpt.hdr10 = true;
    const auto hdrEdid = buildEdid(hdrOpt);
    EXPECT_EQ(hdrEdid.size(), EDID_BYTES);
    EXPECT_EQ(edidBlockChecksum(hdrEdid.data()), 0U);
    EXPECT_EQ(edidBlockChecksum(hdrEdid.data() + 128), 0U);

    // Verify CTA-861 Block 1 contains both Colorimetry (0xE3 0x05 0xC0) and HDR Static Metadata
    // (0xE6 0x06 0x05).
    bool foundColorimetry = false;
    bool foundHdrStatic = false;
    for (size_t i = 132; i + 3 < 255; ++i) {
        if (hdrEdid[i] == 0xE3U && hdrEdid[i + 1] == 0x05U && hdrEdid[i + 2] == 0xC0U) {
            foundColorimetry = true;
        }
        if (hdrEdid[i] == 0xE6U && hdrEdid[i + 1] == 0x06U && hdrEdid[i + 2] == 0x05U) {
            foundHdrStatic = true;
        }
    }
    EXPECT(foundColorimetry);
    EXPECT(foundHdrStatic);
}

static void test_reservations_v11_upgrade_compat() {
    TEST("satdisplay lease_book: v1.1 32-byte registry blobs zero-extend cleanly to v1.2 64-byte "
         "reservations");
    std::array<uint8_t, 32> v11Blob{};
    // Slot 0 = 0x0102030405060708, Slot 3 = 0x1122334455667788
    const uint64_t id0 = 0x0102030405060708ULL;
    const uint64_t id3 = 0x1122334455667788ULL;
    std::memcpy(v11Blob.data() + 0, &id0, 8);
    std::memcpy(v11Blob.data() + 24, &id3, 8);

    const auto parsed = reservationsFrom(v11Blob);
    EXPECT(parsed.has_value());
    if (parsed) {
        EXPECT_EQ((*parsed)[0], id0);
        EXPECT_EQ((*parsed)[1], 0ULL);
        EXPECT_EQ((*parsed)[2], 0ULL);
        EXPECT_EQ((*parsed)[3], id3);
        for (size_t i = 4; i < MAX_DISPLAYS; ++i) EXPECT_EQ((*parsed)[i], 0ULL);
    }

    // Invalid blob size rejected cleanly.
    std::array<uint8_t, 20> badBlob{};
    EXPECT(!reservationsFrom(badBlob).has_value());
}

int main() {
    return satellite::test::runMain("test_satdisplay_protocol", []() {
        test_protocol_v12_layout_and_validation();
        test_edid_sdr_and_hdr10_cta861();
        test_reservations_v11_upgrade_compat();
    });
}
