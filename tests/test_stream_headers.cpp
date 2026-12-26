// SPDX-License-Identifier: LGPL-3.0-or-later
// What a keyframe says of reordering, on parameter sets made here field by field and
// on some that encoders wrote.
#include "screen_test_support.h"

#include "core/screen/stream_headers.h"
#include "test_util.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace satellite::screen;
using satellite::screen::test::Bytes;
using satellite::screen::test::fromHex;

namespace {

// The syntax elements of both standards: u(n), ue(v) and se(v).
class Bits {
  public:
    Bits& u(uint32_t bits, uint64_t value) {
        for (uint32_t i = bits; i > 0; i--) bits_.push_back(((value >> (i - 1)) & 1U) != 0);
        return *this;
    }
    Bits& ue(uint32_t value) {
        const uint64_t coded = uint64_t{value} + 1;
        uint32_t length = 0;
        while ((coded >> (length + 1)) != 0) length++;
        return u(length, 0).u(length + 1, coded);
    }
    Bits& se(int32_t value) {
        return ue(value > 0 ? static_cast<uint32_t>(value) * 2 - 1
                            : static_cast<uint32_t>(-value) * 2);
    }
    // The stop bit, the padding, and a 3 wherever the bytes would read as a start code.
    Bytes escaped() const {
        std::vector<bool> all = bits_;
        all.push_back(true);
        while (all.size() % 8 != 0) all.push_back(false);
        Bytes out;
        int zeros = 0;
        for (size_t i = 0; i < all.size(); i += 8) {
            uint32_t byte = 0;
            for (size_t bit = 0; bit < 8; bit++) byte = byte * 2 + (all[i + bit] ? 1U : 0U);
            if (zeros == 2 && byte <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            out.push_back(static_cast<uint8_t>(byte));
            zeros = byte == 0 ? zeros + 1 : 0;
        }
        return out;
    }

  private:
    std::vector<bool> bits_;
};

Bytes h264Picture() { return fromHex("0000016588840021"); }
Bytes hevcPicture() { return fromHex("0000012601af0921"); }
Bytes startCode() { return fromHex("00000001"); }

Bytes operator+(const Bytes& a, const Bytes& b) {
    Bytes out = a;
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

struct H264Set {
    uint32_t profile = 66;
    uint32_t refFrames = 1;
    bool usability = true;
    bool restrictions = true;
    uint32_t reorder = 0;
    uint32_t buffered = 1;
    uint32_t orderType = 2;
    bool scaling = false; // High profiles: lists of both sizes, one cut short by a 0
    bool interlaced = false;
    bool cropped = false;
    bool everything = false; // each optional part of the usability information
    uint32_t schedules = 1;  // of the HRD parameters, when `everything`

    void hrd(Bits& b) const {
        b.ue(schedules - 1).u(4, 1).u(4, 2);
        for (uint32_t i = 0; i < schedules; i++) b.ue(1000 + i).ue(2000).u(1, 0);
        b.u(5, 23).u(5, 23).u(5, 23).u(5, 24);
    }
    void usabilityInformation(Bits& b) const {
        const uint32_t on = everything ? 1 : 0;
        b.u(1, on);
        if (everything) b.u(8, 255).u(16, 4).u(16, 3); // an aspect ratio in full
        b.u(1, on);
        if (everything) b.u(1, 1);
        b.u(1, on);
        if (everything) b.u(3, 5).u(1, 0).u(1, 1).u(24, 0x010101);
        b.u(1, on);
        if (everything) b.ue(0).ue(0);
        b.u(1, on);
        if (everything) b.u(32, 1).u(32, 120).u(1, 1); // its zeros must be escaped
        b.u(1, on);
        if (everything) hrd(b);
        b.u(1, on);
        if (everything) hrd(b);
        if (everything) b.u(1, 0);
        b.u(1, 0);
        b.u(1, restrictions ? 1 : 0);
        if (restrictions) b.u(1, 1).ue(0).ue(0).ue(10).ue(10).ue(reorder).ue(buffered);
    }
    Bytes nal() const {
        Bits b;
        b.u(8, 0x67).u(8, profile).u(8, 0).u(8, 40).ue(0);
        if (profile >= 100) {
            const uint32_t chroma = profile == 244 ? 3 : 1;
            b.ue(chroma);
            if (chroma == 3) b.u(1, 0);
            b.ue(0).ue(0).u(1, 0).u(1, scaling ? 1 : 0);
            for (int list = 0; scaling && list < (chroma == 3 ? 12 : 8); list++) {
                const bool present = list % 2 == 0;
                b.u(1, present ? 1 : 0);
                if (!present) continue;
                if (list == 0) {
                    b.se(-8); // the next scale is 0: nothing more of this list is written
                    continue;
                }
                for (int i = 0; i < (list < 6 ? 16 : 64); i++) b.se(i % 2 == 0 ? 3 : -3);
            }
        }
        b.ue(4).ue(orderType);
        if (orderType == 0) b.ue(4);
        if (orderType == 1) b.u(1, 0).se(-2).se(1).ue(2).se(4).se(-4);
        b.ue(refFrames).u(1, 0).ue(119).ue(67).u(1, interlaced ? 0 : 1);
        if (interlaced) b.u(1, 0);
        b.u(1, 1).u(1, cropped ? 1 : 0);
        if (cropped) b.ue(0).ue(0).ue(0).ue(4);
        b.u(1, usability ? 1 : 0);
        if (usability) usabilityInformation(b);
        return b.escaped();
    }
    Reordering found() const {
        return whatReordering(VideoCodec::H264, startCode() + nal() + h264Picture());
    }
};

struct HevcSet {
    uint32_t subLayers = 1;
    bool layerDetails = false; // each sub-layer's own profile and level
    bool eachLayer = true;     // the ordering information names every sub-layer
    std::vector<uint32_t> reorder = {0};
    uint32_t chroma = 1;
    bool cropped = true;
    uint32_t nuhLayer = 0;

    Bytes nal() const {
        Bits b;
        b.u(1, 0).u(6, 33).u(6, nuhLayer).u(3, 1);
        b.u(4, 0).u(3, subLayers - 1).u(1, 1);
        b.u(8, 1).u(32, 0x60000000).u(48, 0x900000000000).u(8, 120);
        for (uint32_t i = 0; i + 1 < subLayers; i++) b.u(2, layerDetails ? 3 : 0);
        for (uint32_t i = subLayers - 1; subLayers > 1 && i < 8; i++) b.u(2, 0);
        for (uint32_t i = 0; layerDetails && i + 1 < subLayers; i++) b.u(48, 1).u(40, 0).u(8, 90);
        b.ue(0).ue(chroma);
        if (chroma == 3) b.u(1, 0);
        b.ue(1920).ue(1088).u(1, cropped ? 1 : 0);
        if (cropped) b.ue(0).ue(0).ue(0).ue(4);
        b.ue(0).ue(0).ue(4).u(1, eachLayer ? 1 : 0);
        for (const uint32_t pictures : reorder) b.ue(4).ue(pictures).ue(0);
        b.ue(0).ue(3).ue(0).ue(3).ue(0).ue(0); // and more, which nobody here reads
        return b.escaped();
    }
    Reordering found() const {
        return whatReordering(VideoCodec::Hevc, startCode() + nal() + hevcPicture());
    }
};

void expectFound(Reordering found, Reordering expected) {
    EXPECT_EQ(std::string_view(reorderingName(found)), std::string_view(reorderingName(expected)));
    EXPECT(found == expected);
}

void testH264() {
    TEST("H.264: restrictions with nothing reordered and no picture held say it");
    expectFound(H264Set{}.found(), Reordering::SaysNone);

    TEST("H.264: whatever else the set carries in front of them");
    for (const uint32_t profile : {66U, 77U, 100U, 244U}) {
        for (const uint32_t orderType : {0U, 1U, 2U}) {
            for (const bool more : {false, true}) {
                H264Set set;
                set.profile = profile;
                set.orderType = orderType;
                set.scaling = set.interlaced = set.cropped = set.everything = more;
                set.schedules = more ? 32 : 1;
                set.refFrames = set.buffered = 4;
                expectFound(set.found(), Reordering::SaysNone);
                set.reorder = 1;
                expectFound(set.found(), Reordering::Allowed);
            }
        }
    }

    TEST("H.264: no usability information, or none of the restrictions: not said");
    H264Set silent;
    silent.usability = false;
    expectFound(silent.found(), Reordering::NotSaid);
    silent.usability = true;
    silent.restrictions = false;
    expectFound(silent.found(), Reordering::NotSaid);
    silent.everything = true;
    expectFound(silent.found(), Reordering::NotSaid);

    TEST("H.264: more pictures buffered than referred to; as many or fewer are none held");
    H264Set held;
    held.refFrames = 2;
    held.buffered = 3;
    expectFound(held.found(), Reordering::HoldsPictures);
    held.buffered = 2;
    expectFound(held.found(), Reordering::SaysNone);

    TEST("H.264: a set cut at any byte never says it");
    H264Set whole;
    whole.profile = 100;
    whole.everything = whole.scaling = true;
    const Bytes nal = whole.nal();
    for (size_t size = 1; size < nal.size(); size++) {
        const Bytes cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT(whatReordering(VideoCodec::H264, startCode() + cut + h264Picture()) !=
               Reordering::SaysNone);
    }
    H264Set tooMany;
    tooMany.everything = true;
    tooMany.schedules = 33;
    expectFound(tooMany.found(), Reordering::Malformed);
}

void testHevc() {
    TEST("HEVC: nothing reordered says it, whatever stands in front");
    expectFound(HevcSet{}.found(), Reordering::SaysNone);
    HevcSet other;
    other.chroma = 3;
    other.cropped = false;
    expectFound(other.found(), Reordering::SaysNone);

    TEST("HEVC: one sub-layer that reorders is enough, whichever it is");
    for (const bool details : {false, true}) {
        HevcSet layers;
        layers.subLayers = 3;
        layers.layerDetails = details;
        layers.reorder = {0, 0, 0};
        expectFound(layers.found(), Reordering::SaysNone);
        for (size_t layer = 0; layer < 3; layer++) {
            layers.reorder = {0, 0, 0};
            layers.reorder[layer] = 1;
            expectFound(layers.found(), Reordering::Allowed);
        }
    }

    TEST("HEVC: ordering information for the highest sub-layer alone stands for all");
    HevcSet top;
    top.subLayers = 3;
    top.eachLayer = false;
    expectFound(top.found(), Reordering::SaysNone);
    top.reorder = {2};
    expectFound(top.found(), Reordering::Allowed);

    TEST("HEVC: more sub-layers than there can be is no set");
    HevcSet eight;
    eight.subLayers = 8;
    eight.reorder = std::vector<uint32_t>(8, 0);
    expectFound(eight.found(), Reordering::Malformed);

    TEST("HEVC: a set cut before the ordering information never says it");
    const Bytes nal = HevcSet{}.nal();
    for (size_t size = 1; size < nal.size() - 4; size++) {
        const Bytes cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT(whatReordering(VideoCodec::Hevc, startCode() + cut + hevcPicture()) !=
               Reordering::SaysNone);
    }

    TEST("HEVC: another layer's set is not one a viewer reads");
    HevcSet enhancement;
    enhancement.nuhLayer = 1;
    expectFound(enhancement.found(), Reordering::NoParameterSet);
}

void testAccessUnit() {
    TEST("no parameter set, one after the picture, no bytes at all");
    const Bytes set = H264Set{}.nal();
    expectFound(whatReordering(VideoCodec::H264, h264Picture()), Reordering::NoParameterSet);
    expectFound(whatReordering(VideoCodec::H264, h264Picture() + startCode() + set),
                Reordering::NoParameterSet);
    expectFound(whatReordering(VideoCodec::H264, {}), Reordering::NoParameterSet);
    expectFound(whatReordering(VideoCodec::Hevc, startCode()), Reordering::NoParameterSet);
    expectFound(whatReordering(VideoCodec::Hevc, startCode() + HevcSet{}.nal()),
                Reordering::SaysNone);

    TEST("a set of the other codec is none");
    expectFound(whatReordering(VideoCodec::Hevc, startCode() + set + hevcPicture()),
                Reordering::NoParameterSet);

    TEST("other units in front, either start code, and zeros behind a unit change nothing");
    const Bytes delimiter = fromHex("0000000109f0");
    const Bytes shortStart = fromHex("000001");
    const Bytes zeros = fromHex("000000");
    expectFound(whatReordering(VideoCodec::H264, delimiter + shortStart + set + zeros +
                                                     startCode() + fromHex("68ce3c80") +
                                                     h264Picture()),
                Reordering::SaysNone);

    TEST("every set has to say it");
    H264Set second;
    second.restrictions = false;
    expectFound(whatReordering(VideoCodec::H264,
                               startCode() + set + startCode() + second.nal() + h264Picture()),
                Reordering::NotSaid);

    TEST("every finding has a name of its own");
    std::vector<std::string> names;
    for (const Reordering found :
         {Reordering::SaysNone, Reordering::NoParameterSet, Reordering::Malformed,
          Reordering::NotSaid, Reordering::Allowed, Reordering::HoldsPictures}) {
        const std::string name = reorderingName(found);
        EXPECT(!name.empty());
        for (const std::string& other : names) EXPECT(other != name);
        names.push_back(name);
    }
}

// 1280x720 at 60, one keyframe each, read back with another parser.
void testWrittenByEncoders() {
    struct Case {
        const char* what;
        VideoCodec codec;
        const char* set;
        Reordering found;
    };
    for (const Case& c : {
             Case{"H.264 in software, for low latency", VideoCodec::H264,
                  "67640020acb200a00b760220000003002000000f11e30649", Reordering::SaysNone},
             Case{"H.264 in software, with B-frames", VideoCodec::H264,
                  "67640020acd9405005bb0110000003001000000780f1831960", Reordering::Allowed},
             Case{"H.264 from a Mac's hardware, in real time", VideoCodec::H264,
                  "2764001fac56805005b9", Reordering::NotSaid},
             Case{"HEVC from a Mac's hardware, in real time", VideoCodec::Hevc,
                  "420101016000000300b0000003000003005da00280802d16205ee45914bff2e7f13fac05a810"
                  "101004",
                  Reordering::SaysNone},
             Case{"HEVC in software, no B-frames", VideoCodec::Hevc,
                  "420101016000000300900000030000030078a00280802d16592a4932bc05a020000003002000"
                  "000781",
                  Reordering::SaysNone},
             Case{"HEVC in software, with B-frames", VideoCodec::Hevc,
                  "420101016000000300900000030000030078a00280802d165959a4932bc05a02000003000200"
                  "0003007810",
                  Reordering::Allowed},
         }) {
        TEST(c.what);
        const Bytes picture = c.codec == VideoCodec::H264 ? h264Picture() : hevcPicture();
        expectFound(whatReordering(c.codec, startCode() + fromHex(c.set) + picture), c.found);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_stream_headers", [] {
        testH264();
        testHevc();
        testAccessUnit();
        testWrittenByEncoders();
    });
}
