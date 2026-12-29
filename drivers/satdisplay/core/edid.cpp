// SPDX-License-Identifier: MIT
#include "core/edid.h"

#include <algorithm>
#include <span>

namespace satdisplay {

namespace {

constexpr std::array<std::uint8_t, 8> HEADER{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
constexpr std::size_t VENDOR_AT = 8;
constexpr std::size_t PRODUCT_AT = 10;
constexpr std::size_t SERIAL_AT = 12;
constexpr std::size_t MADE_AT = 16;
constexpr std::size_t VERSION_AT = 18;
constexpr std::size_t INPUT_AT = 20;
constexpr std::size_t SIZE_CM_AT = 21;
constexpr std::size_t GAMMA_AT = 23;
constexpr std::size_t CHROMATICITY_AT = 25;
constexpr std::size_t STANDARD_TIMINGS_AT = 38;
constexpr std::size_t TIMING_AT = 54;
constexpr std::size_t SERIAL_TEXT_AT = 72;
constexpr std::size_t NAME_AT = 90;
constexpr std::size_t RANGE_AT = 108;
constexpr std::size_t EXTENSION_COUNT_AT = 126;
constexpr std::size_t CHECKSUM_AT = EDID_BLOCK_BYTES - 1;
constexpr std::array<std::size_t, 4> DESCRIPTORS_AT{TIMING_AT, SERIAL_TEXT_AT, NAME_AT, RANGE_AT};
constexpr std::size_t DESCRIPTOR_BYTES = 18;
constexpr std::size_t DESCRIPTOR_TAG_AT = 3;
constexpr std::size_t DESCRIPTOR_TEXT_AT = 5;
constexpr std::size_t DESCRIPTOR_TEXT_BYTES = DESCRIPTOR_BYTES - DESCRIPTOR_TEXT_AT;

constexpr std::array<std::uint8_t, 2> MADE{1, 36};
constexpr std::array<std::uint8_t, 2> VERSION{1, 4};
constexpr std::uint8_t DIGITAL_8_BIT_DISPLAYPORT = 0xa5;
constexpr std::uint8_t DIGITAL_10_BIT_DISPLAYPORT = 0xb5;
constexpr std::array<std::uint8_t, 2> GAMMA_AND_FEATURES{0x78, 0x0a};
constexpr std::array<std::uint8_t, 10> CHROMATICITY_SDR{0xee, 0x91, 0xa3, 0x54, 0x4c,
                                                        0x99, 0x26, 0x0f, 0x50, 0x54};
constexpr std::array<std::uint8_t, 10> CHROMATICITY_BT2020{0xee, 0x91, 0xb5, 0x4a, 0x2c,
                                                           0xcc, 0x21, 0x0c, 0x50, 0x54};
constexpr std::size_t STANDARD_TIMING_BYTES = 16;
constexpr std::uint8_t UNUSED_STANDARD_TIMING = 0x01;
constexpr std::uint8_t ONE_EXTENSION = 1;

constexpr std::uint8_t SERIAL_TEXT_TAG = 0xff;
constexpr std::uint8_t NAME_TAG = 0xfc;
constexpr std::uint8_t RANGE_TAG = 0xfd;
constexpr std::uint8_t LINE_FEED = 0x0a;
constexpr std::uint8_t CARRIAGE_RETURN = 0x0d;
constexpr std::uint8_t SPACE = 0x20;
constexpr std::uint8_t LAST_PRINTABLE = 0x7e;

constexpr std::array<std::uint8_t, 4> CTA_HEADER{0x02, 0x03, 0x04, 0x00};

constexpr unsigned BYTE_BITS = 8;
constexpr unsigned NIBBLE_BITS = 4;
constexpr unsigned NIBBLE_MASK = 0x0f;
constexpr unsigned LETTER_BITS = 5;
constexpr unsigned LETTER_MASK = 0x1f;
constexpr unsigned LETTERS = 26;

constexpr std::uint32_t MAX_DIMENSION = 4095;
constexpr std::uint32_t MAX_CENTIMETRES = 255;
constexpr std::uint32_t MILLIMETRES_PER_CENTIMETRE = 10;
constexpr std::uint32_t MILLIHERTZ_PER_HERTZ = 1'000;
constexpr std::uint32_t HERTZ_PER_10_KILOHERTZ = 10'000;
constexpr std::uint32_t HERTZ_PER_10_MEGAHERTZ = 10'000'000;
constexpr std::uint32_t HERTZ_PER_KILOHERTZ = 1'000;

constexpr std::uint32_t HORIZONTAL_BLANKING_SHARE = 5;
constexpr std::uint32_t MIN_HORIZONTAL_BLANKING = 160;
constexpr std::uint32_t BLANKING_ALIGNMENT = 8;
constexpr std::uint32_t VERTICAL_BLANKING_SHARE = 20;
constexpr std::uint32_t MIN_VERTICAL_BLANKING = 45;
constexpr std::uint32_t SYNC_OFFSET_SHARE = 3;
constexpr std::uint32_t SYNC_WIDTH_SHARE = 5;
constexpr std::uint32_t MAX_SYNC_OFFSET = 255;
constexpr std::uint8_t VERTICAL_SYNC = 0x35;
constexpr std::uint8_t DIGITAL_SEPARATE_SYNC = 0x1a;

constexpr std::uint64_t MAX_PIXEL_CLOCK_HZ = 0xffffULL * HERTZ_PER_10_KILOHERTZ;
constexpr std::uint32_t MAX_EDID_REFRESH_MILLIHERTZ = 255'000;
constexpr std::uint32_t FALLBACK_REFRESH_MILLIHERTZ = 60'000;

constexpr std::uint32_t RANGE_MIN_VERTICAL_HZ = 30;
constexpr std::uint32_t RANGE_MAX_VERTICAL_HZ = 60;
constexpr std::uint8_t RANGE_MIN_HORIZONTAL_KHZ = 30;
constexpr std::uint32_t RANGE_FLOOR_HORIZONTAL_KHZ = 30;
constexpr std::uint32_t RANGE_CEILING_HORIZONTAL_KHZ = 255;
constexpr std::uint32_t RANGE_FLOOR_PIXEL_CLOCK = 30;
constexpr std::uint8_t RANGE_LIMITS_ONLY = 0x01;

struct Timing {
    DetailedTiming detailed;
    std::uint16_t syncOffset{};
    std::uint16_t syncWidth{};
};

std::uint8_t low(const std::uint64_t value) { return static_cast<std::uint8_t>(value & 0xffU); }

std::uint8_t encodedLetter(const char letter) {
    return letter < 'A' || letter > 'Z' ? 1 : static_cast<std::uint8_t>(letter - 'A' + 1);
}

std::uint16_t encodedVendor(const std::array<char, 3>& vendor) {
    return static_cast<std::uint16_t>((unsigned{encodedLetter(vendor[0])} << (2 * LETTER_BITS)) |
                                      (unsigned{encodedLetter(vendor[1])} << LETTER_BITS) |
                                      unsigned{encodedLetter(vendor[2])});
}

void putLittleEndian(const std::span<std::uint8_t> out, const std::uint32_t value) {
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = low(value >> (BYTE_BITS * index));
    }
}

std::uint32_t readLittleEndian(const std::span<const std::uint8_t> in) {
    std::uint32_t value = 0;
    for (std::size_t index = in.size(); index > 0; --index) {
        value = (value << BYTE_BITS) | unsigned{in[index - 1]};
    }
    return value;
}

std::uint8_t centimetres(const std::uint32_t millimetres) {
    return static_cast<std::uint8_t>(
        std::clamp((millimetres + MILLIMETRES_PER_CENTIMETRE / 2) / MILLIMETRES_PER_CENTIMETRE, 1U,
                   MAX_CENTIMETRES));
}

EdidOptions sanitised(const EdidOptions& options) {
    EdidOptions safe = options;
    safe.width = std::clamp(options.width, 1U, MAX_DIMENSION);
    safe.height = std::clamp(options.height, 1U, MAX_DIMENSION);
    safe.refreshMillihertz = std::max(options.refreshMillihertz, 1U);
    safe.widthMillimetres = std::clamp(options.widthMillimetres, 1U, MAX_DIMENSION);
    safe.heightMillimetres = std::clamp(options.heightMillimetres, 1U, MAX_DIMENSION);
    return safe;
}

std::uint16_t horizontalBlanking(const std::uint32_t width) {
    const std::uint32_t share =
        std::max(width / HORIZONTAL_BLANKING_SHARE, MIN_HORIZONTAL_BLANKING);
    return static_cast<std::uint16_t>((share + BLANKING_ALIGNMENT - 1) & ~(BLANKING_ALIGNMENT - 1));
}

std::uint16_t verticalBlanking(const std::uint32_t height) {
    return static_cast<std::uint16_t>(
        std::max(height / VERTICAL_BLANKING_SHARE, MIN_VERTICAL_BLANKING));
}

std::uint64_t totalPixels(const EdidOptions& options) {
    return static_cast<std::uint64_t>(options.width + horizontalBlanking(options.width)) *
           (options.height + verticalBlanking(options.height));
}

std::uint64_t pixelClockHz(const EdidOptions& options, const std::uint32_t refreshMillihertz) {
    return totalPixels(options) * refreshMillihertz / MILLIHERTZ_PER_HERTZ;
}

std::uint32_t timingRefresh(const EdidOptions& options) {
    const std::uint32_t asked = options.refreshMillihertz;
    if (pixelClockHz(options, asked) <= MAX_PIXEL_CLOCK_HZ &&
        asked <= MAX_EDID_REFRESH_MILLIHERTZ) {
        return asked;
    }
    const std::uint32_t capped = std::min(asked, FALLBACK_REFRESH_MILLIHERTZ);
    if (pixelClockHz(options, capped) <= MAX_PIXEL_CLOCK_HZ) { return capped; }
    return static_cast<std::uint32_t>(MAX_PIXEL_CLOCK_HZ * MILLIHERTZ_PER_HERTZ /
                                      totalPixels(options));
}

Timing timingFor(const EdidOptions& options) {
    const std::uint16_t hBlank = horizontalBlanking(options.width);
    const std::uint64_t clockHz = pixelClockHz(options, timingRefresh(options));
    Timing timing;
    timing.detailed = {
        static_cast<std::uint32_t>(std::max<std::uint64_t>(clockHz / HERTZ_PER_10_KILOHERTZ, 1)),
        static_cast<std::uint16_t>(options.width), hBlank,
        static_cast<std::uint16_t>(options.height), verticalBlanking(options.height)};
    timing.syncOffset = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(hBlank / SYNC_OFFSET_SHARE, MAX_SYNC_OFFSET));
    timing.syncWidth = static_cast<std::uint16_t>(hBlank / SYNC_WIDTH_SHARE);
    return timing;
}

std::uint8_t highNibbles(const std::uint32_t upper, const std::uint32_t lower) {
    return low(((upper >> BYTE_BITS) << NIBBLE_BITS) | (lower >> BYTE_BITS));
}

void writeDetailedTiming(const std::span<std::uint8_t, DESCRIPTOR_BYTES> out, const Timing& timing,
                         const EdidOptions& options) {
    const DetailedTiming& detailed = timing.detailed;
    putLittleEndian(out.subspan<0, 2>(), detailed.pixelClock10kHz);
    out[2] = low(detailed.horizontalActive);
    out[3] = low(detailed.horizontalBlanking);
    out[4] = highNibbles(detailed.horizontalActive, detailed.horizontalBlanking);
    out[5] = low(detailed.verticalActive);
    out[6] = low(detailed.verticalBlanking);
    out[7] = highNibbles(detailed.verticalActive, detailed.verticalBlanking);
    out[8] = low(timing.syncOffset);
    out[9] = low(timing.syncWidth);
    out[10] = VERTICAL_SYNC;
    out[12] = low(options.widthMillimetres);
    out[13] = low(options.heightMillimetres);
    out[14] = highNibbles(options.widthMillimetres, options.heightMillimetres);
    out[17] = DIGITAL_SEPARATE_SYNC;
}

std::uint32_t ceilingDivide(const std::uint64_t numerator, const std::uint64_t denominator) {
    return static_cast<std::uint32_t>((numerator + denominator - 1) / denominator);
}

void writeRangeLimits(const std::span<std::uint8_t, DESCRIPTOR_BYTES> out,
                      const DetailedTiming& timing) {
    const std::uint64_t hTotal = std::uint64_t{timing.horizontalActive} + timing.horizontalBlanking;
    const std::uint64_t vTotal = std::uint64_t{timing.verticalActive} + timing.verticalBlanking;
    const std::uint64_t pixelHz = std::uint64_t{timing.pixelClock10kHz} * HERTZ_PER_10_KILOHERTZ;
    const std::uint32_t verticalHz = ceilingDivide(pixelHz, hTotal * vTotal);
    const std::uint32_t horizontalKhz = ceilingDivide(pixelHz, hTotal * HERTZ_PER_KILOHERTZ);
    out[DESCRIPTOR_TAG_AT] = RANGE_TAG;
    out[5] = low(std::min(RANGE_MIN_VERTICAL_HZ, verticalHz));
    out[6] = low(std::max(RANGE_MAX_VERTICAL_HZ, verticalHz));
    out[7] = RANGE_MIN_HORIZONTAL_KHZ;
    out[8] =
        low(std::clamp(horizontalKhz, RANGE_FLOOR_HORIZONTAL_KHZ, RANGE_CEILING_HORIZONTAL_KHZ));
    out[9] = low(std::max(RANGE_FLOOR_PIXEL_CLOCK, ceilingDivide(pixelHz, HERTZ_PER_10_MEGAHERTZ)));
    out[10] = RANGE_LIMITS_ONLY;
    out[11] = LINE_FEED;
    std::fill(out.begin() + 12, out.end(), SPACE);
}

std::string printable(const std::string_view text) {
    std::string kept;
    for (const char character : text.substr(0, EDID_NAME_CHARS)) {
        const auto code = static_cast<unsigned char>(character);
        kept.push_back(code >= SPACE && code <= LAST_PRINTABLE ? character : ' ');
    }
    while (!kept.empty() && kept.back() == ' ') { kept.pop_back(); }
    return kept;
}

void writeText(const std::span<std::uint8_t, DESCRIPTOR_BYTES> out, const std::uint8_t tag,
               const std::string_view text) {
    out[DESCRIPTOR_TAG_AT] = tag;
    const std::string kept = printable(text);
    std::fill(out.begin() + DESCRIPTOR_TEXT_AT, out.end(), SPACE);
    std::copy(kept.begin(), kept.end(), out.begin() + DESCRIPTOR_TEXT_AT);
    out[DESCRIPTOR_TEXT_AT + kept.size()] = LINE_FEED;
}

void writeChecksum(const std::span<std::uint8_t, EDID_BLOCK_BYTES> block) {
    unsigned sum = 0;
    for (std::size_t at = 0; at < CHECKSUM_AT; ++at) { sum += block[at]; }
    block[CHECKSUM_AT] = low(0x100U - (sum & 0xffU));
}

bool sumsToZero(const std::span<const std::uint8_t, EDID_BLOCK_BYTES> block) {
    unsigned sum = 0;
    for (const std::uint8_t value : block) { sum += value; }
    return (sum & 0xffU) == 0;
}

template <std::size_t AT> std::span<std::uint8_t, DESCRIPTOR_BYTES> descriptor(Edid& edid) {
    return std::span<std::uint8_t, EDID_BYTES>(edid).subspan<AT, DESCRIPTOR_BYTES>();
}

void writeHeaderAndBasics(Edid& edid, const EdidOptions& options) {
    std::copy(HEADER.begin(), HEADER.end(), edid.begin());
    const std::uint16_t vendor = encodedVendor(options.identity.vendor);
    edid[VENDOR_AT] = low(unsigned{vendor} >> BYTE_BITS);
    edid[VENDOR_AT + 1] = low(vendor);
    putLittleEndian(std::span(edid).subspan(PRODUCT_AT, 2), options.identity.productCode);
    putLittleEndian(std::span(edid).subspan(SERIAL_AT, 4), options.identity.serialNumber);
    std::copy(MADE.begin(), MADE.end(), edid.begin() + MADE_AT);
    std::copy(VERSION.begin(), VERSION.end(), edid.begin() + VERSION_AT);
    edid[INPUT_AT] = options.hdr10 ? DIGITAL_10_BIT_DISPLAYPORT : DIGITAL_8_BIT_DISPLAYPORT;
    edid[SIZE_CM_AT] = centimetres(options.widthMillimetres);
    edid[SIZE_CM_AT + 1] = centimetres(options.heightMillimetres);
    std::copy(GAMMA_AND_FEATURES.begin(), GAMMA_AND_FEATURES.end(), edid.begin() + GAMMA_AT);
    const auto& chroma = options.hdr10 ? CHROMATICITY_BT2020 : CHROMATICITY_SDR;
    std::copy(chroma.begin(), chroma.end(), edid.begin() + CHROMATICITY_AT);
    std::fill_n(edid.begin() + STANDARD_TIMINGS_AT, STANDARD_TIMING_BYTES, UNUSED_STANDARD_TIMING);
}

std::optional<char> decodedLetter(const unsigned code) {
    if (code == 0 || code > LETTERS) { return std::nullopt; }
    return static_cast<char>('A' + code - 1);
}

} // namespace

Edid buildEdid(const EdidOptions& options) {
    const EdidOptions safe = sanitised(options);
    const Timing timing = timingFor(safe);
    Edid edid{};
    writeHeaderAndBasics(edid, safe);
    writeDetailedTiming(descriptor<TIMING_AT>(edid), timing, safe);
    writeText(descriptor<SERIAL_TEXT_AT>(edid), SERIAL_TEXT_TAG,
              std::to_string(safe.identity.serialNumber));
    writeText(descriptor<NAME_AT>(edid), NAME_TAG, safe.name);
    writeRangeLimits(descriptor<RANGE_AT>(edid), timing.detailed);
    edid[EXTENSION_COUNT_AT] = ONE_EXTENSION;
    writeChecksum(std::span<std::uint8_t, EDID_BYTES>(edid).first<EDID_BLOCK_BYTES>());

    std::uint8_t* const ext = edid.data() + EDID_BLOCK_BYTES;
    std::copy(CTA_HEADER.begin(), CTA_HEADER.end(), ext);
    if (safe.hdr10) {
        std::size_t pos = 4U;
        // CTA-861 Colorimetry Data Block (Extended Tag 0x05): BT.2020 RGB | BT.2020 YCC.
        ext[pos++] = 0xe3U;
        ext[pos++] = 0x05U;
        ext[pos++] = 0xc0U;
        ext[pos++] = 0x00U;
        // CTA-861 HDR Static Metadata Data Block (Extended Tag 0x06): SDR + SMPTE ST 2084 PQ.
        ext[pos++] = 0xe6U;
        ext[pos++] = 0x06U;
        ext[pos++] = 0x05U; // Traditional SDR (bit 0) + SMPTE ST 2084 PQ (bit 2)
        ext[pos++] = 0x01U; // Static Metadata Type 1
        ext[pos++] = 0x8eU; // Max luminance (~1000 nits)
        ext[pos++] = 0x76U; // Max frame-average luminance (~400 nits)
        ext[pos++] = 0x00U; // Min luminance (~0.005 nits)
        ext[2] = static_cast<std::uint8_t>(pos);
    }
    writeChecksum(std::span<std::uint8_t, EDID_BYTES>(edid).last<EDID_BLOCK_BYTES>());
    return edid;
}

bool checksumsHold(const Edid& edid) {
    const std::span<const std::uint8_t, EDID_BYTES> bytes(edid);
    return sumsToZero(bytes.first<EDID_BLOCK_BYTES>()) &&
           sumsToZero(bytes.last<EDID_BLOCK_BYTES>());
}

std::optional<EdidIdentity> readIdentity(const Edid& edid) {
    const unsigned vendor =
        (unsigned{edid[VENDOR_AT]} << BYTE_BITS) | unsigned{edid[VENDOR_AT + 1]};
    const auto first = decodedLetter((vendor >> (2 * LETTER_BITS)) & LETTER_MASK);
    const auto second = decodedLetter((vendor >> LETTER_BITS) & LETTER_MASK);
    const auto third = decodedLetter(vendor & LETTER_MASK);
    if (!first || !second || !third) { return std::nullopt; }
    const std::span<const std::uint8_t> bytes(edid);
    return EdidIdentity{{*first, *second, *third},
                        static_cast<std::uint16_t>(readLittleEndian(bytes.subspan(PRODUCT_AT, 2))),
                        readLittleEndian(bytes.subspan(SERIAL_AT, 4))};
}

std::optional<std::string> readName(const Edid& edid) {
    for (const std::size_t at : DESCRIPTORS_AT) {
        if (edid[at] != 0 || edid[at + 1] != 0 || edid[at + 2] != 0 ||
            edid[at + DESCRIPTOR_TAG_AT] != NAME_TAG || edid[at + 4] != 0) {
            continue;
        }
        std::string name;
        for (std::size_t index = 0; index < DESCRIPTOR_TEXT_BYTES; ++index) {
            const std::uint8_t code = edid[at + DESCRIPTOR_TEXT_AT + index];
            if (code == 0 || code == LINE_FEED || code == CARRIAGE_RETURN) { break; }
            if (code < SPACE || code > LAST_PRINTABLE) { return std::nullopt; }
            name.push_back(static_cast<char>(code));
        }
        while (!name.empty() && name.back() == ' ') { name.pop_back(); }
        if (!name.empty()) { return name; }
    }
    return std::nullopt;
}

DetailedTiming readPreferredTiming(const Edid& edid) {
    const std::span<const std::uint8_t> in = std::span<const std::uint8_t>(edid).subspan(TIMING_AT);
    const auto twelveBits = [&in](const std::size_t lowAt, const std::size_t nibblesAt,
                                  const unsigned shift) {
        return static_cast<std::uint16_t>(
            unsigned{in[lowAt]} |
            (((unsigned{in[nibblesAt]} >> shift) & NIBBLE_MASK) << BYTE_BITS));
    };
    return {readLittleEndian(in.first(2)), twelveBits(2, 4, 4), twelveBits(3, 4, 0),
            twelveBits(5, 7, 4), twelveBits(6, 7, 0)};
}

} // namespace satdisplay
