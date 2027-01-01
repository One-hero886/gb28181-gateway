#include "rtp/rtp_packet.h"
#include "rtsp/g711_rtp_packetizer.h"
#include "rtsp/rtcp_sr.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                             \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

#define EXPECT_EQ(a, b)                                                               \
    do {                                                                              \
        const auto lhs_ = (a);                                                        \
        const auto rhs_ = (b);                                                        \
        if (!(lhs_ == rhs_)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

// 1. G.711A (PT=8) & G.711U (PT=0) packetization, 90k->8k clock conversion, seq wrap, and counters
void TestG711RtpPacketizerFixedSamples() {
    EXPECT_EQ(gb28181::Pts90kToAudio8k(0), 0u);
    EXPECT_EQ(gb28181::Pts90kToAudio8k(90000), 8000u);
    EXPECT_EQ(gb28181::Pts90kToAudio8k(91800), 8160u);
    // Unwrapped 64-bit pts_90k > 2^33 must NOT overflow 64-bit multiply
    constexpr int64_t kLargePts0 = (int64_t{1} << 33) + 90000;
    constexpr int64_t kLargePts1 = (int64_t{1} << 33) + 91800;
    EXPECT_EQ(gb28181::Pts90kToAudio8k(kLargePts0), 763557741u);
    EXPECT_EQ(gb28181::Pts90kToAudio8k(kLargePts1) - gb28181::Pts90kToAudio8k(kLargePts0), 160u);

    // PCMA (PT=8), seq wrap across 0xFFFF -> 0x0000
    {
        gb28181::G711RtpPacketizer pkt(gb28181::AudioCodec::G711A, 0xA1B2C3D4u, 0xFFFFu);
        EXPECT_EQ(pkt.payload_type(), 8u);

        std::vector<std::vector<uint8_t>> emitted;
        auto collect = [&](const uint8_t* data, size_t len) {
            emitted.emplace_back(data, data + len);
            return true;
        };

        gb28181::AudioFrame f0;
        f0.codec = gb28181::AudioCodec::G711A;
        f0.pts_90k = 90000;
        f0.pts_ms = 1000;
        f0.payload.assign(160, 0xD5u);

        gb28181::AudioFrame f1;
        f1.codec = gb28181::AudioCodec::G711A;
        f1.pts_90k = 91800;
        f1.pts_ms = 1020;
        f1.payload.assign(160, 0x2Au);

        EXPECT_TRUE(pkt.PacketizeFrame(f0, collect));
        EXPECT_TRUE(pkt.PacketizeFrame(f1, collect));
        EXPECT_EQ(emitted.size(), static_cast<size_t>(2));
        EXPECT_EQ(pkt.packets_sent(), 2u);
        EXPECT_EQ(pkt.octets_sent(), 320u);
        EXPECT_EQ(pkt.next_seq(), 1u);
        EXPECT_EQ(pkt.last_rtp_ts(), 8160u);

        gb28181::RtpPacketView v0, v1;
        EXPECT_TRUE(gb28181::ParseRtpPacket(emitted[0].data(), emitted[0].size(), v0));
        EXPECT_EQ(v0.payload_type, 8u);
        EXPECT_TRUE(v0.marker); // First packet carries talkspurt start marker
        EXPECT_EQ(v0.seq, 0xFFFFu);
        EXPECT_EQ(v0.timestamp, 8000u);
        EXPECT_EQ(v0.ssrc, 0xA1B2C3D4u);
        EXPECT_EQ(v0.payload_len, 160u);
        EXPECT_EQ(v0.payload[0], 0xD5u);
        EXPECT_EQ(v0.payload[159], 0xD5u);

        EXPECT_TRUE(gb28181::ParseRtpPacket(emitted[1].data(), emitted[1].size(), v1));
        EXPECT_EQ(v1.payload_type, 8u);
        EXPECT_TRUE(!v1.marker);
        EXPECT_EQ(v1.seq, 0x0000u);
        EXPECT_EQ(v1.timestamp, 8160u);
        EXPECT_EQ(v1.ssrc, 0xA1B2C3D4u);
        EXPECT_EQ(v1.payload_len, 160u);
        EXPECT_EQ(v1.payload[0], 0x2Au);
    }

    // PCMU (PT=0), 320B multi-packet frame splits into 2 x 160B with +160 rtp_ts
    {
        gb28181::G711RtpPacketizer pkt(gb28181::AudioCodec::G711U, 0x01020304u, 10u);
        EXPECT_EQ(pkt.payload_type(), 0u);

        gb28181::AudioFrame f;
        f.codec = gb28181::AudioCodec::G711U;
        f.pts_90k = 180000;
        f.payload.resize(320);
        for (size_t i = 0; i < 320; ++i) {
            f.payload[i] = static_cast<uint8_t>(i & 0xFFu);
        }
        std::vector<std::vector<uint8_t>> emitted;
        EXPECT_TRUE(pkt.PacketizeFrame(f, [&](const uint8_t* data, size_t len) {
            emitted.emplace_back(data, data + len);
            return true;
        }));
        EXPECT_EQ(emitted.size(), static_cast<size_t>(2));
        gb28181::RtpPacketView v0, v1;
        EXPECT_TRUE(gb28181::ParseRtpPacket(emitted[0].data(), emitted[0].size(), v0));
        EXPECT_TRUE(gb28181::ParseRtpPacket(emitted[1].data(), emitted[1].size(), v1));
        EXPECT_EQ(v0.payload_type, 0u);
        EXPECT_EQ(v0.timestamp, 16000u);
        EXPECT_EQ(v0.payload_len, 160u);
        EXPECT_EQ(v1.payload_type, 0u);
        EXPECT_EQ(v1.timestamp, 16160u);
        EXPECT_EQ(v1.payload_len, 160u);
        EXPECT_EQ(v1.payload[0], 160u);
    }

    // Reject empty payload, codec mismatch, AudioCodec::None, and early-stop callback
    {
        gb28181::G711RtpPacketizer none_pkt(gb28181::AudioCodec::None, 1u, 1u);
        gb28181::AudioFrame f;
        f.codec = gb28181::AudioCodec::G711A;
        f.payload.assign(160, 0x11u);
        int called = 0;
        EXPECT_TRUE(!none_pkt.PacketizeFrame(f, [&](const uint8_t*, size_t) {
            ++called;
            return true;
        }));
        EXPECT_EQ(called, 0);

        gb28181::G711RtpPacketizer pcma_pkt(gb28181::AudioCodec::G711A, 1u, 1u);
        gb28181::AudioFrame empty_f;
        empty_f.codec = gb28181::AudioCodec::G711A;
        EXPECT_TRUE(!pcma_pkt.PacketizeFrame(empty_f, [&](const uint8_t*, size_t) { return true; }));

        gb28181::AudioFrame wrong_codec;
        wrong_codec.codec = gb28181::AudioCodec::G711U;
        wrong_codec.payload.assign(160, 0x22u);
        EXPECT_TRUE(!pcma_pkt.PacketizeFrame(wrong_codec, [&](const uint8_t*, size_t) { return true; }));

        gb28181::AudioFrame two_pkt;
        two_pkt.codec = gb28181::AudioCodec::G711A;
        two_pkt.payload.assign(320, 0x33u);
        int stop_calls = 0;
        EXPECT_TRUE(!pcma_pkt.PacketizeFrame(two_pkt, [&](const uint8_t*, size_t) {
            ++stop_calls;
            return false;
        }));
        EXPECT_EQ(stop_calls, 1);
    }
}

// 2. Fixed 28-byte RFC 3550 §6.4.1 RTCP Sender Report hex layout
void TestBuildRtcpSrFixed28Bytes() {
    gb28181::RtcpSrParams params;
    params.ssrc = 0x12345678u;
    params.wallclock_us = 1700000000ULL * 1000000ULL + 500000ULL; // 1700000000.5s
    params.rtp_timestamp = 90000u;                                 // 0x00015F90
    params.packet_count = 25u;                                     // 0x00000019
    params.octet_count = 4000u;                                    // 0x00000FA0

    const std::array<uint8_t, 28> actual = gb28181::BuildRtcpSr(params);
    // NTP MSW = 1700000000 + 2208988800 = 3908988800 = 0xE8FE6F80
    // NTP LSW = (500000 << 32) / 1000000 = 0x80000000
    const std::array<uint8_t, 28> expected = {
        0x80, 0xC8, 0x00, 0x06,
        0x12, 0x34, 0x56, 0x78,
        0xE8, 0xFE, 0x6F, 0x80,
        0x80, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x5F, 0x90,
        0x00, 0x00, 0x00, 0x19,
        0x00, 0x00, 0x0F, 0xA0
    };
    EXPECT_TRUE(actual == expected);

    // Boundary: wallclock_us == 0 -> NTP MSW = 2208988800 = 0x83AA7E80, LSW = 0
    gb28181::RtcpSrParams epoch0;
    epoch0.ssrc = 0xDEADBEEFu;
    epoch0.wallclock_us = 0;
    const auto sr0 = gb28181::BuildRtcpSr(epoch0);
    EXPECT_EQ(sr0[0], 0x80u);
    EXPECT_EQ(sr0[1], 0xC8u);
    EXPECT_EQ(sr0[2], 0x00u);
    EXPECT_EQ(sr0[3], 0x06u);
    EXPECT_EQ(sr0[8], 0x83u);
    EXPECT_EQ(sr0[9], 0xAAu);
    EXPECT_EQ(sr0[10], 0x7Eu);
    EXPECT_EQ(sr0[11], 0x80u);
    EXPECT_EQ(sr0[12], 0x00u);
    EXPECT_EQ(sr0[13], 0x00u);
    EXPECT_EQ(sr0[14], 0x00u);
    EXPECT_EQ(sr0[15], 0x00u);
}

} // namespace

int main() {
    TestG711RtpPacketizerFixedSamples();
    TestBuildRtcpSrFixed28Bytes();

    if (g_failures == 0) {
        std::printf("ALL test_g711_rtp_rtcp PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_g711_rtp_rtcp FAILED with %d failure(s)\n", g_failures);
    return 1;
}
