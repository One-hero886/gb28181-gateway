#include "http_flv/flv_muxer.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_failures = 0;

void CheckBytes(const std::vector<uint8_t>& actual,
                const std::vector<uint8_t>& expected,
                const char* label,
                int line) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL line %d (%s): size actual=%zu expected=%zu\n",
                     line, label, actual.size(), expected.size());
        std::fprintf(stderr, "  actual  :");
        for (size_t i = 0; i < actual.size() && i < 64; ++i) {
            std::fprintf(stderr, " %02X", actual[i]);
        }
        std::fprintf(stderr, "\n  expected:");
        for (size_t i = 0; i < expected.size() && i < 64; ++i) {
            std::fprintf(stderr, " %02X", expected[i]);
        }
        std::fprintf(stderr, "\n");
        ++g_failures;
    }
}

#define EXPECT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);             \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

#define EXPECT_EQ(a, b)                                                              \
    do {                                                                             \
        const auto lhs_ = (a);                                                       \
        const auto rhs_ = (b);                                                       \
        if (lhs_ != rhs_) {                                                          \
            std::fprintf(stderr, "FAIL line %d: %s != %s\n", __LINE__, #a, #b);      \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

#define EXPECT_BYTES(actual, expected) CheckBytes((actual), (expected), #actual, __LINE__)

// SPEC-v1 D1: 13-byte video-only FLV file header.
void TestD1FlvHeader() {
    const std::vector<uint8_t> expected = {
        0x46, 0x4C, 0x56, 0x01, 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00
    };
    const auto header = gb28181::BuildFlvHeader();
    EXPECT_EQ(header.size(), 13u);
    EXPECT_BYTES(header, expected);
}

// SPEC-v1 D2: 40-byte AVC Sequence Header Tag for SPS(4B) + PPS(5B).
void TestD2AvcSequenceHeaderTag() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    const std::vector<uint8_t> expected = {
        // 11B FLV Tag Header
        0x09, 0x00, 0x00, 0x19, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        // 25B VideoTagHeader + AVCDecoderConfigurationRecord
        0x17, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x42, 0xC0, 0x1F, 0xFF, 0xE1,
        0x00, 0x04, 0x67, 0x42, 0xC0, 0x1F,
        0x01, 0x00, 0x05, 0x68, 0xCB, 0x80, 0xCC, 0xB2,
        // 4B PrevTagSize = 11 + 25 = 36 (0x24)
        0x00, 0x00, 0x00, 0x24
    };

    const auto tag = gb28181::BuildAvcSequenceHeaderTag(sps, pps, 0);
    EXPECT_EQ(tag.size(), 40u);
    EXPECT_BYTES(tag, expected);

    // Malformed inputs must be rejected cleanly without OOB reads.
    EXPECT_TRUE(gb28181::BuildAvcSequenceHeaderTag({0x67, 0x42, 0xC0}, pps, 0).empty());
    EXPECT_TRUE(gb28181::BuildAvcSequenceHeaderTag(sps, {}, 0).empty());
}

// SPEC-v1 D3: TimestampExtended (dts_ms > 0xFFFFFF, > 4.66h).
void TestD3TimestampExtended() {
    const std::vector<uint8_t> avcc_idr = {0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84};
    const auto tag = gb28181::BuildAvcVideoTag(true, 0x01020304u, 0, avcc_idr);
    EXPECT_EQ(tag.size(), 11u + 5u + 7u + 4u);
    if (tag.size() >= 8) {
        EXPECT_EQ(tag[4], 0x02u);
        EXPECT_EQ(tag[5], 0x03u);
        EXPECT_EQ(tag[6], 0x04u);
        EXPECT_EQ(tag[7], 0x01u);
    }

    // Sequence Header Tag must also honor TimestampExtended for mid-stream SPS/PPS changes.
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const auto seq_tag = gb28181::BuildAvcSequenceHeaderTag(sps, pps, 0x01020304u);
    EXPECT_EQ(seq_tag.size(), 40u);
    if (seq_tag.size() >= 8) {
        EXPECT_EQ(seq_tag[4], 0x02u);
        EXPECT_EQ(seq_tag[5], 0x03u);
        EXPECT_EQ(seq_tag[6], 0x04u);
        EXPECT_EQ(seq_tag[7], 0x01u);
    }
}

// SPEC-v1 D4: HTTP/1.1 Chunked framing of 13-byte FLV header ("d\r\n" + 13B + "\r\n").
void TestD4HttpChunkedFraming() {
    const auto header = gb28181::BuildFlvHeader();
    const auto chunk = gb28181::WrapHttpChunk(header);

    const std::vector<uint8_t> expected = {
        0x64, 0x0D, 0x0A,
        0x46, 0x4C, 0x56, 0x01, 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00,
        0x0D, 0x0A
    };
    EXPECT_EQ(chunk.size(), 18u);
    EXPECT_BYTES(chunk, expected);
    EXPECT_TRUE(gb28181::WrapHttpChunk(nullptr, 0).empty());
}

// Video Tag exact bytes: IDR vs non-IDR, positive & negative CompositionTime (SI24), PrevTagSize.
void TestAvcVideoTagAndCompositionTime() {
    const std::vector<uint8_t> avcc_idr = {0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84};
    // Keyframe, dts=0x00000028 (40ms), cts=80ms (0x000050), DataSize=5+7=12 (0x0C), PrevTagSize=11+12=23 (0x17)
    const std::vector<uint8_t> expected_idr = {
        0x09, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00,
        0x17, 0x01, 0x00, 0x00, 0x50,
        0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84,
        0x00, 0x00, 0x00, 0x17
    };
    EXPECT_BYTES(gb28181::BuildAvcVideoTag(true, 40u, 80, avcc_idr), expected_idr);

    // Inter-frame (P/B), FrameType=2 -> 0x27, cts=-40 (24-bit signed two's complement = 0xFFFFD8).
    const std::vector<uint8_t> avcc_p = {0x00, 0x00, 0x00, 0x02, 0x41, 0x9A};
    const std::vector<uint8_t> expected_p = {
        0x09, 0x00, 0x00, 0x0B, 0x00, 0x00, 0x50, 0x00, 0x00, 0x00, 0x00,
        0x27, 0x01, 0xFF, 0xFF, 0xD8,
        0x00, 0x00, 0x00, 0x02, 0x41, 0x9A,
        0x00, 0x00, 0x00, 0x16
    };
    EXPECT_BYTES(gb28181::BuildAvcVideoTag(false, 80u, -40, avcc_p), expected_p);

    // Empty AVCC payload rejected.
    EXPECT_TRUE(gb28181::BuildAvcVideoTag(true, 0, 0, {}).empty());
}

// Edge 1 + Edge 2: Per-sink 0-based monotonic timestamps, PTS-DTS cts, >0xFFFFFF, and mid-stream SPS/PPS tag timestamp.
void TestPerSinkTimestampNormalizerAndMidStreamSeqHeader() {
    gb28181::FlvTimestampNormalizer sink_a;
    gb28181::FlvTimestampNormalizer sink_b;

    EXPECT_TRUE(!sink_a.has_base());
    EXPECT_EQ(sink_a.last_dts_ms(), 0u);

    // First frame anchors sink_a at 0ms with composition offset PTS - DTS = 80ms.
    const auto f1 = sink_a.Normalize(1000080, 1000000);
    EXPECT_TRUE(sink_a.has_base());
    EXPECT_EQ(f1.dts_ms, 0u);
    EXPECT_EQ(f1.cts_ms, 80);

    // Normal monotonic advance.
    const auto f2 = sink_a.Normalize(1000040, 1000040);
    EXPECT_EQ(f2.dts_ms, 40u);
    EXPECT_EQ(f2.cts_ms, 0);

    // Backward DTS jitter must not break monotonicity (clamped to last_dts_ms = 40).
    const auto f3 = sink_a.Normalize(1000020, 1000020);
    EXPECT_EQ(f3.dts_ms, 40u);
    EXPECT_EQ(f3.cts_ms, 0);

    // > 0xFFFFFF (~4.66h) offset must preserve full 32-bit dts_ms and encode TimestampExtended.
    const int64_t big_dts = 1000000LL + 0x01020304LL;
    const auto f4 = sink_a.Normalize(big_dts + 120, big_dts);
    EXPECT_EQ(f4.dts_ms, 0x01020304u);
    EXPECT_EQ(f4.cts_ms, 120);
    EXPECT_EQ(sink_a.last_dts_ms(), 0x01020304u);

    // Mid-stream SPS/PPS update emits a new AVC Sequence Header Tag anchored at sink_a.last_dts_ms().
    const std::vector<uint8_t> new_sps = {0x67, 0x64, 0x00, 0x28, 0xAC};
    const std::vector<uint8_t> new_pps = {0x68, 0xEE, 0x3C, 0xB0};
    const auto new_seq = gb28181::BuildAvcSequenceHeaderTag(new_sps, new_pps, sink_a.last_dts_ms());
    EXPECT_EQ(new_seq.size(), 11u + 25u + 4u);
    if (new_seq.size() == 40u) {
        // Timestamp bytes [4..7] match 0x01020304 -> 02 03 04 01
        EXPECT_EQ(new_seq[4], 0x02u);
        EXPECT_EQ(new_seq[5], 0x03u);
        EXPECT_EQ(new_seq[6], 0x04u);
        EXPECT_EQ(new_seq[7], 0x01u);
        // Profile/compat/level reflect new SPS bytes [1..3] = 64 00 28
        EXPECT_EQ(new_seq[17], 0x64u);
        EXPECT_EQ(new_seq[18], 0x00u);
        EXPECT_EQ(new_seq[19], 0x28u);
    }

    // Late-joining sink_b starts at its own 0ms baseline independently of sink_a.
    const auto b1 = sink_b.Normalize(big_dts + 40, big_dts);
    EXPECT_EQ(b1.dts_ms, 0u);
    EXPECT_EQ(b1.cts_ms, 40);
    EXPECT_EQ(sink_b.last_dts_ms(), 0u);

    // Extreme CTS values clamp to signed 24-bit bounds [-0x800000, 0x7FFFFF].
    const auto clamp_hi = sink_b.Normalize(big_dts + 40 + 20000000LL, big_dts + 40);
    EXPECT_EQ(clamp_hi.cts_ms, 0x7FFFFF);
    const auto clamp_lo = sink_b.Normalize(big_dts + 80 - 20000000LL, big_dts + 80);
    EXPECT_EQ(clamp_lo.cts_ms, -0x800000);
}

// Ticket 14 Cycle 4: FLV header has_audio=true (0x05), G.711A/U Audio Tag (0x72/0x82),
// TimestampExtended, and shared-base NormalizeAudio.
void TestG711AudioTagAndFlvHeaderAudioFlag() {
    const auto hdr_av = gb28181::BuildFlvHeader(/*has_audio=*/true);
    const std::vector<uint8_t> expected_av = {
        0x46, 0x4C, 0x56, 0x01, 0x05, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00
    };
    EXPECT_BYTES(hdr_av, expected_av);

    std::vector<uint8_t> pcm160(160);
    for (size_t i = 0; i < pcm160.size(); ++i) {
        pcm160[i] = static_cast<uint8_t>((i * 5u + 1u) & 0xFFu);
    }

    // PCMA (SoundFormat=7 -> 0x72) with >0xFFFFFF TimestampExtended (0x01020304)
    const auto pcma_tag = gb28181::BuildG711AudioTag(
        gb28181::AudioCodec::G711A, 0x01020304u, pcm160.data(), pcm160.size());
    EXPECT_EQ(pcma_tag.size(), 11u + 1u + 160u + 4u);
    if (pcma_tag.size() == 176u) {
        EXPECT_EQ(pcma_tag[0], 0x08u);  // TagType = Audio
        EXPECT_EQ(pcma_tag[1], 0x00u);
        EXPECT_EQ(pcma_tag[2], 0x00u);
        EXPECT_EQ(pcma_tag[3], 0xA1u);  // DataSize = 161
        EXPECT_EQ(pcma_tag[4], 0x02u);
        EXPECT_EQ(pcma_tag[5], 0x03u);
        EXPECT_EQ(pcma_tag[6], 0x04u);
        EXPECT_EQ(pcma_tag[7], 0x01u);  // TimestampExtended
        EXPECT_EQ(pcma_tag[11], 0x72u); // PCMA SoundHeader
        EXPECT_EQ(pcma_tag[12], pcm160[0]);
        EXPECT_EQ(pcma_tag[171], pcm160[159]);
        // PrevTagSize = 11 + 161 = 172 = 0x000000AC
        EXPECT_EQ(pcma_tag[172], 0x00u);
        EXPECT_EQ(pcma_tag[173], 0x00u);
        EXPECT_EQ(pcma_tag[174], 0x00u);
        EXPECT_EQ(pcma_tag[175], 0xACu);
    }

    // PCMU (SoundFormat=8 -> 0x82)
    const auto pcmu_tag = gb28181::BuildG711AudioTag(
        gb28181::AudioCodec::G711U, 20u, pcm160.data(), pcm160.size());
    EXPECT_EQ(pcmu_tag.size(), 176u);
    if (pcmu_tag.size() == 176u) {
        EXPECT_EQ(pcmu_tag[0], 0x08u);
        EXPECT_EQ(pcmu_tag[11], 0x82u);
        EXPECT_EQ(pcmu_tag[6], 20u);
    }

    // Invalid codec / empty payload rejected
    EXPECT_TRUE(gb28181::BuildG711AudioTag(gb28181::AudioCodec::None, 0, pcm160.data(), 160).empty());
    EXPECT_TRUE(gb28181::BuildG711AudioTag(gb28181::AudioCodec::G711A, 0, nullptr, 0).empty());

    // NormalizeAudio shares video base_dts_ms_ without perturbing last_dts_ms()
    gb28181::FlvTimestampNormalizer norm;
    EXPECT_EQ(norm.NormalizeAudio(1000), 0u);
    (void)norm.Normalize(1080, 1000); // anchors base_dts_ms_ = 1000, last_dts_ms_ = 0
    EXPECT_EQ(norm.NormalizeAudio(990), 0u);
    EXPECT_EQ(norm.NormalizeAudio(1020), 20u);
    EXPECT_EQ(norm.NormalizeAudio(1040), 40u);
    EXPECT_EQ(norm.NormalizeAudio(1030), 40u); // monotonic clamp
    EXPECT_EQ(norm.last_dts_ms(), 0u);         // video last_dts_ms unaffected
}

} // namespace

int main() {
    TestD1FlvHeader();
    TestD2AvcSequenceHeaderTag();
    TestD3TimestampExtended();
    TestD4HttpChunkedFraming();
    TestAvcVideoTagAndCompositionTime();
    TestPerSinkTimestampNormalizerAndMidStreamSeqHeader();
    TestG711AudioTagAndFlvHeaderAudioFlag();

    if (g_failures == 0) {
        std::printf("ALL test_flv_muxer PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_flv_muxer FAILED with %d failure(s)\n", g_failures);
    return 1;
}
