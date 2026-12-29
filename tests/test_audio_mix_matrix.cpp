// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure zero-allocation RFC 7845 Vorbis channel matrix tests ({1,2,6,8} -> {2,6,8})
// plus empirical libopus 1.6.1 decode verification of RFC 6716 ptime-matched Cast
// stereo silence frames (5 ms 0xEC, 10 ms 0xF4, 20 ms 0xFC) and viewer audio pick rules.
#include "core/cast/rtp_packetizer.h"
#include "core/screen/audio_mix_matrix.h"
#include "core/screen/media_wire.h"
#include "core/screen/stream_params.h"
#include "test_util.h"

#include <opus/opus.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace satellite::screen;
using namespace satellite::cast;

namespace {

bool approx(float a, float b, float eps = 1e-4F) noexcept { return std::fabs(a - b) <= eps; }

void testDownmix71To51PreservesDiscreteCenterAndLfe() {
    TEST("7.1 -> 5.1 Vorbis downmix preserves discrete FC & LFE and folds SL/SR into RL/RR");
    // RFC 7845 7.1: [FL, FC, FR, SL, SR, RL, RR, LFE]
    const std::array<float, 8> in8 = {0.20F, 0.85F, -0.30F, 0.40F, -0.50F, 0.10F, 0.25F, 0.90F};
    std::array<float, 6> out6{};
    EXPECT(convertVorbisChannels(in8.data(), 8U, 6U, 1U, out6.data()));
    // RFC 7845 5.1: [FL, FC, FR, clamp(RL + BS775*SL), clamp(RR + BS775*SR), LFE]
    EXPECT(approx(out6[0], 0.20F));
    EXPECT(approx(out6[1], 0.85F));
    EXPECT(approx(out6[2], -0.30F));
    EXPECT(approx(out6[3], 0.10F + 0.40F * VORBIS_BS775_COEFF));
    EXPECT(approx(out6[4], 0.25F - 0.50F * VORBIS_BS775_COEFF));
    EXPECT(approx(out6[5], 0.90F));

    // Verify clamping prevents overflow past [-1.0, +1.0].
    const std::array<float, 8> hot8 = {0.0F, 0.0F, 0.0F, 0.9F, -0.9F, 0.9F, -0.9F, 0.0F};
    EXPECT(convertVorbisChannels(hot8.data(), 8U, 6U, 1U, out6.data()));
    EXPECT(approx(out6[3], 1.0F));
    EXPECT(approx(out6[4], -1.0F));
}

void testUpmix51To71AndStereoToSurround() {
    TEST("5.1 -> 7.1 Vorbis upmix preserves all 6 beds and zeroes side surrounds");
    const std::array<float, 6> in6 = {0.11F, 0.22F, 0.33F, 0.44F, 0.55F, 0.66F};
    std::array<float, 8> out8{};
    EXPECT(convertVorbisChannels(in6.data(), 6U, 8U, 1U, out8.data()));
    EXPECT(approx(out8[0], 0.11F));
    EXPECT(approx(out8[1], 0.22F));
    EXPECT(approx(out8[2], 0.33F));
    EXPECT(approx(out8[3], 0.0F));
    EXPECT(approx(out8[4], 0.0F));
    EXPECT(approx(out8[5], 0.44F));
    EXPECT(approx(out8[6], 0.55F));
    EXPECT(approx(out8[7], 0.66F));

    TEST("2.0 -> 5.1 and 2.0 -> 7.1 place FL at index 0 and FR at index 2 (RFC 7845)");
    const std::array<float, 2> in2 = {0.75F, -0.45F};
    std::array<float, 6> out51{};
    EXPECT(convertVorbisChannels(in2.data(), 2U, 6U, 1U, out51.data()));
    EXPECT(approx(out51[0], 0.75F));
    EXPECT(approx(out51[1], 0.0F));
    EXPECT(approx(out51[2], -0.45F));
    EXPECT(approx(out51[3], 0.0F));
    EXPECT(approx(out51[4], 0.0F));
    EXPECT(approx(out51[5], 0.0F));

    std::array<float, 8> out71{};
    EXPECT(convertVorbisChannels(in2.data(), 2U, 8U, 1U, out71.data()));
    EXPECT(approx(out71[0], 0.75F));
    EXPECT(approx(out71[1], 0.0F));
    EXPECT(approx(out71[2], -0.45F));
    for (size_t i = 3U; i < 8U; ++i) EXPECT(approx(out71[i], 0.0F));

    TEST("1.0 -> 2.0/5.1/7.1 and 6/8 -> 2.0 conversions all succeed cleanly");
    const std::array<float, 1> in1 = {0.5F};
    std::array<float, 2> out2{};
    EXPECT(convertVorbisChannels(in1.data(), 1U, 2U, 1U, out2.data()));
    EXPECT(approx(out2[0], 0.5F));
    EXPECT(approx(out2[1], 0.5F));
    EXPECT(convertVorbisChannels(in6.data(), 6U, 2U, 1U, out2.data()));
    EXPECT(approx(out2[0], 0.11F + (0.22F + 0.44F) * VORBIS_BS775_COEFF));
    EXPECT(approx(out2[1], 0.33F + (0.22F + 0.55F) * VORBIS_BS775_COEFF));
    EXPECT(!convertVorbisChannels(in2.data(), 4U, 2U, 1U, out2.data()));
}

void testCastSilenceFramesDecodeWithRealLibopus() {
    TEST("RFC 6716 ptime-matched stereo Cast silence packets decode cleanly in linked libopus");
    int err = 0;
    OpusDecoder* const dec = opus_decoder_create(48000, 2, &err);
    EXPECT_EQ(err, OPUS_OK);
    EXPECT(dec != nullptr);

    struct Case {
        uint32_t ptimeMs;
        uint8_t expectedToc;
        int expectedSamplesPerCh;
        uint8_t expectedTailCount;
    };
    const std::array<Case, 3> cases = {{
        {5U, 0xECU, 240, 12U},
        {10U, 0xF4U, 480, 6U},
        {20U, 0xFCU, 960, 3U},
    }};
    std::vector<float> pcm(size_t{960U} * 2U, 1.0F);
    for (const Case& c : cases) {
        const auto pkt = OpusRtpPacketizer::silenceFrameForPtime(c.ptimeMs);
        EXPECT_EQ(int{pkt[0]}, int{c.expectedToc});
        EXPECT_EQ(int{OpusRtpPacketizer::silenceTailCountForPtime(c.ptimeMs)},
                  int{c.expectedTailCount});
        std::fill(pcm.begin(), pcm.end(), 1.0F);
        const int decoded = opus_decode_float(dec, pkt.data(), static_cast<opus_int32>(pkt.size()),
                                              pcm.data(), 960, 0);
        EXPECT_EQ(decoded, c.expectedSamplesPerCh);
        for (int i = 0; i < decoded * 2; ++i) {
            EXPECT(std::fabs(pcm[static_cast<size_t>(i)]) < 1e-4F);
        }
    }
    opus_decoder_destroy(dec);
}

void testAudioHeaderChannelFlagsAndViewerPreferredChannels() {
    TEST("AudioHeader bits 2..3 encode/decode 2.0/5.1/7.1 while preserving legacy 0x00");
    EXPECT_EQ(int{decodeAudioChannelFlags(0x00U)}, 0);
    EXPECT_EQ(int{encodeAudioChannelFlags(2U)}, 0x04);
    EXPECT_EQ(int{decodeAudioChannelFlags(encodeAudioChannelFlags(2U))}, 2);
    EXPECT_EQ(int{encodeAudioChannelFlags(6U)}, 0x08);
    EXPECT_EQ(int{decodeAudioChannelFlags(encodeAudioChannelFlags(6U))}, 6);
    EXPECT_EQ(int{encodeAudioChannelFlags(8U)}, 0x0C);
    EXPECT_EQ(int{decodeAudioChannelFlags(encodeAudioChannelFlags(8U))}, 8);

    std::array<uint8_t, 64> wire{};
    const std::array<uint8_t, 4> payload = {1, 2, 3, 4};
    AudioHeader hdr;
    hdr.seq = 7U;
    hdr.flags = encodeAudioChannelFlags(6U);
    const size_t n = encodeAudio(hdr, payload, {}, wire);
    EXPECT(n > 0U);
    const auto decoded = decodeAudio(std::span<const uint8_t>(wire.data(), n));
    EXPECT(decoded.has_value());
    if (decoded.has_value()) { EXPECT_EQ(int{decodeAudioChannelFlags(decoded->header.flags)}, 6); }

    TEST("preferredAudioChannels clamps Auto without blocking explicit QuickSettings surround");
    ViewerDescriptor v;
    v.maxAudioChannels = 8U;
    v.preferredAudioChannels = 2U;
    EXPECT_EQ(int{pickAudioChannels(v)}, 2);

    QuickSettings qs51;
    qs51.audioChannels = 6U;
    EXPECT_EQ(int{pickAudioChannels(applyQuickSettings(v, qs51))}, 6);

    QuickSettings qs71;
    qs71.audioChannels = 8U;
    EXPECT_EQ(int{pickAudioChannels(applyQuickSettings(v, qs71))}, 8);

    QuickSettings qsReset;
    qsReset.audioChannels = 0U;
    QuickSettings qsBackToAuto = mergeQuickSettings(qs71, qsReset);
    EXPECT(!qsBackToAuto.audioChannels.has_value());
    EXPECT_EQ(int{pickAudioChannels(applyQuickSettings(v, qsBackToAuto))}, 2);
}

} // namespace

int main() {
    return satellite::test::runMain("test_audio_mix_matrix", [] {
        testDownmix71To51PreservesDiscreteCenterAndLfe();
        testUpmix51To71AndStereoToSurround();
        testCastSilenceFramesDecodeWithRealLibopus();
        testAudioHeaderChannelFlagsAndViewerPreferredChannels();
    });
}
