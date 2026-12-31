#include "demux/h264_utils.h"
#include "demux/ps_demuxer.h"
#include "media/media_source.h"
#include "ps_test_helpers.h"
#include "rtp/rtp_packet.h"
#include "rtsp/h264_rtp_packetizer.h"
#include "rtsp/rtsp_codec.h"

#include <cstdint>
#include <cstdio>
#include <string_view>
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

using gb28181::AppendRtspInterleavedFrame;
using gb28181::H264RtpPacketizer;
using gb28181::MediaFrame;
using gb28181::MediaFramePtr;
using gb28181::MediaSink;
using gb28181::MediaSource;
using gb28181::ParseRtpPacket;
using gb28181::PsDemuxer;
using gb28181::PsVideoFrame;
using gb28181::RtpPacketView;
using gb28181::RtspParseStatus;
using gb28181::TryConsumeRtspInterleaved;

void AppendAvccNaluVec(std::vector<uint8_t>& avcc, const std::vector<uint8_t>& nalu) {
    gb28181::AppendAvccNalu(avcc, nalu.data(), nalu.size());
}

std::vector<uint8_t> MakeDeterministicNalu(uint8_t nal_hdr, size_t len) {
    std::vector<uint8_t> nalu(len);
    nalu[0] = nal_hdr;
    for (size_t i = 1; i < len; ++i) {
        nalu[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    return nalu;
}

std::vector<uint8_t> MakeAnnexB(const std::vector<std::vector<uint8_t>>& nalus) {
    std::vector<uint8_t> out;
    for (const auto& n : nalus) {
        out.push_back(0x00);
        out.push_back(0x00);
        out.push_back(0x00);
        out.push_back(0x01);
        out.insert(out.end(), n.begin(), n.end());
    }
    return out;
}

// 1. Single NALU (<= 1400B) & exact 1400B/1401B boundary + Interleaved '$' 4-byte framing
void TestSingleNaluBoundaryAndInterleaved() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    H264RtpPacketizer pkt(/*ssrc=*/0x11223344u, /*pt=*/96, /*initial_seq=*/100, /*mtu=*/1400);

    // Non-keyframe exact 1400B NALU -> 1 Single NALU RTP packet with M=1, NO inline SPS/PPS
    const auto p_1400 = MakeDeterministicNalu(0x41, 1400);
    MediaFrame f_p;
    f_p.is_keyframe = false;
    f_p.pts_90k = 9000;
    f_p.dts_90k = 9000;
    AppendAvccNaluVec(f_p.avcc_payload, p_1400);

    std::vector<std::vector<uint8_t>> packets;
    pkt.PacketizeFrame(f_p, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });

    EXPECT_EQ(packets.size(), static_cast<size_t>(1));
    if (packets.size() == 1) {
        RtpPacketView view;
        EXPECT_TRUE(ParseRtpPacket(packets[0].data(), packets[0].size(), view));
        EXPECT_EQ(view.version, static_cast<uint8_t>(2));
        EXPECT_EQ(view.payload_type, static_cast<uint8_t>(96));
        EXPECT_EQ(view.seq, static_cast<uint16_t>(100));
        EXPECT_EQ(view.timestamp, 9000u);
        EXPECT_EQ(view.ssrc, 0x11223344u);
        EXPECT_TRUE(view.marker);
        EXPECT_EQ(view.payload_len, p_1400.size());
        EXPECT_TRUE(std::vector<uint8_t>(view.payload, view.payload + view.payload_len) == p_1400);

        // Interleaved '$' framing: 0x24 <ch=0> <len_hi> <len_lo> <rtp>
        std::vector<uint8_t> framed;
        EXPECT_TRUE(AppendRtspInterleavedFrame(framed, 0, packets[0].data(), packets[0].size()));
        EXPECT_EQ(framed.size(), packets[0].size() + 4u);
        EXPECT_EQ(framed[0], static_cast<uint8_t>(0x24));
        EXPECT_EQ(framed[1], static_cast<uint8_t>(0x00));
        const uint16_t expected_len = static_cast<uint16_t>(packets[0].size());
        EXPECT_EQ(framed[2], static_cast<uint8_t>((expected_len >> 8) & 0xFF));
        EXPECT_EQ(framed[3], static_cast<uint8_t>(expected_len & 0xFF));

        // Round-trip through TryConsumeRtspInterleaved
        uint8_t ch = 0xFF;
        std::string_view rtp_view;
        size_t consumed = 0;
        EXPECT_EQ(TryConsumeRtspInterleaved(
                      std::string_view(reinterpret_cast<const char*>(framed.data()), framed.size()),
                      ch, rtp_view, consumed),
                  RtspParseStatus::Complete);
        EXPECT_EQ(ch, static_cast<uint8_t>(0));
        EXPECT_EQ(consumed, framed.size());
        EXPECT_EQ(rtp_view.size(), packets[0].size());
    }

    // Interleaved rejects >65535 payload
    std::vector<uint8_t> dummy_out;
    EXPECT_TRUE(!AppendRtspInterleavedFrame(dummy_out, 0, p_1400.data(), 70000));

    // Exact 1401B NALU -> FU-A splits into 2 packets (1398 + 2 body bytes)
    const auto p_1401 = MakeDeterministicNalu(0x41, 1401);
    MediaFrame f_1401;
    f_1401.is_keyframe = false;
    f_1401.pts_90k = 12600;
    AppendAvccNaluVec(f_1401.avcc_payload, p_1401);
    packets.clear();
    pkt.PacketizeFrame(f_1401, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });
    EXPECT_EQ(packets.size(), static_cast<size_t>(2));
}

// 2. SPEC-v2 E3: 3000B IDR FU-A (3 fragments), inline SPS/PPS, byte-for-byte reassembly, seq 65535->0 wrap
void TestFuA3000ByteReassemblyInlineSpsPpsAndSeqWrap() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const auto idr_3000 = MakeDeterministicNalu(0x65, 3000); // F=0, NRI=3 (0x60), Type=5

    // Start seq at 65534 so 5 packets (SPS, PPS, FU-A #1, #2, #3) wrap 65534 -> 65535 -> 0 -> 1 -> 2
    H264RtpPacketizer pkt(/*ssrc=*/0xAABBCCDDu, /*pt=*/96, /*initial_seq=*/65534, /*mtu=*/1400);

    MediaFrame f_idr;
    f_idr.is_keyframe = true;
    f_idr.pts_90k = 0x100000005LL; // also checks 32-bit RTP timestamp wrap -> 5
    f_idr.dts_90k = 0x100000005LL;
    AppendAvccNaluVec(f_idr.avcc_payload, idr_3000);

    std::vector<std::vector<uint8_t>> packets;
    pkt.PacketizeFrame(f_idr, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });

    // Expected 5 packets: SPS (M=0), PPS (M=0), FU-A start (M=0), FU-A mid (M=0), FU-A end (M=1)
    EXPECT_EQ(packets.size(), static_cast<size_t>(5));
    if (packets.size() != 5) {
        return;
    }

    const uint16_t expected_seqs[5] = {65534, 65535, 0, 1, 2};
    std::vector<uint8_t> reassembled;

    for (size_t i = 0; i < 5; ++i) {
        RtpPacketView v;
        EXPECT_TRUE(ParseRtpPacket(packets[i].data(), packets[i].size(), v));
        EXPECT_EQ(v.seq, expected_seqs[i]);
        EXPECT_EQ(v.timestamp, 5u);
        EXPECT_EQ(v.ssrc, 0xAABBCCDDu);
        EXPECT_EQ(v.payload_type, static_cast<uint8_t>(96));
        EXPECT_EQ(v.marker, (i == 4)); // ONLY last packet of AU has Marker=1!

        if (i == 0) {
            EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == sps);
        } else if (i == 1) {
            EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == pps);
        } else {
            EXPECT_TRUE(v.payload_len > 2);
            const uint8_t fu_ind = v.payload[0];
            const uint8_t fu_hdr = v.payload[1];
            EXPECT_EQ(fu_ind, static_cast<uint8_t>((0x65u & 0xE0u) | 28u)); // 0x7C
            if (i == 2) {
                EXPECT_EQ(fu_hdr, static_cast<uint8_t>(0x80u | 5u)); // S=1, E=0
                EXPECT_EQ(v.payload_len, static_cast<size_t>(1400));
                reassembled.push_back(static_cast<uint8_t>((fu_ind & 0xE0u) | (fu_hdr & 0x1Fu)));
            } else if (i == 3) {
                EXPECT_EQ(fu_hdr, static_cast<uint8_t>(0x00u | 5u)); // S=0, E=0
                EXPECT_EQ(v.payload_len, static_cast<size_t>(1400));
            } else {
                EXPECT_EQ(fu_hdr, static_cast<uint8_t>(0x40u | 5u)); // S=0, E=1
                EXPECT_EQ(v.payload_len, static_cast<size_t>(2 + 203));
            }
            reassembled.insert(reassembled.end(), v.payload + 2, v.payload + v.payload_len);
        }
    }

    EXPECT_EQ(reassembled.size(), idr_3000.size());
    EXPECT_TRUE(reassembled == idr_3000);
    EXPECT_EQ(pkt.next_seq(), static_cast<uint16_t>(3));

    // Early-stop safety: returning false on packet #3 (first FU-A fragment) halts immediately
    size_t early_count = 0;
    const uint16_t seq_before = pkt.next_seq();
    pkt.PacketizeFrame(f_idr, sps, pps, [&](const uint8_t*, size_t) {
        ++early_count;
        return early_count < 3;
    });
    EXPECT_EQ(early_count, static_cast<size_t>(3));
    EXPECT_EQ(pkt.next_seq(), static_cast<uint16_t>(seq_before + 3));
}

// 3. Multi-NALU AU: only final packet of final NALU gets Marker=1
void TestMultiNaluAuMarkerOnlyOnFinalPacket() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    H264RtpPacketizer pkt(0x01020304u, 96, 10, 1400);
    MediaFrame frame;
    frame.is_keyframe = true;
    frame.pts_90k = 18000;
    // SEI (6) + large IDR slice 1 (2000B -> 2 FU-A) + IDR slice 2 (200B -> Single NALU)
    AppendAvccNaluVec(frame.avcc_payload, MakeDeterministicNalu(0x06, 20));
    AppendAvccNaluVec(frame.avcc_payload, MakeDeterministicNalu(0x65, 2000));
    AppendAvccNaluVec(frame.avcc_payload, MakeDeterministicNalu(0x65, 200));

    std::vector<std::vector<uint8_t>> raw;
    pkt.PacketizeFrame(frame, sps, pps, [&](const uint8_t* data, size_t len) {
        raw.emplace_back(data, data + len);
        return true;
    });
    // SPS(1) + PPS(1) + SEI(1) + IDR1(2) + IDR2(1) = 6 packets
    EXPECT_EQ(raw.size(), static_cast<size_t>(6));
    for (size_t i = 0; i < raw.size(); ++i) {
        RtpPacketView v;
        EXPECT_TRUE(ParseRtpPacket(raw[i].data(), raw[i].size(), v));
        EXPECT_EQ(v.marker, (i + 1 == raw.size()));
    }
}

// 4. Truncated / malformed AVCC payload bounds safety (no OOB read under ASan, no orphan SPS/PPS)
void TestTruncatedAndMalformedAvccSafety() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    // Also clamp tiny MTU (< 16) safely without underflow
    H264RtpPacketizer tiny_mtu_pkt(1u, 96, 0, /*max_rtp_payload_size=*/1);
    EXPECT_TRUE(tiny_mtu_pkt.max_rtp_payload_size() >= H264RtpPacketizer::kMinRtpPayloadSize);

    auto count_packets = [&](const MediaFrame& f) {
        std::vector<std::vector<uint8_t>> out;
        tiny_mtu_pkt.PacketizeFrame(f, sps, pps, [&](const uint8_t* d, size_t n) {
            out.emplace_back(d, d + n);
            return true;
        });
        return out;
    };

    // Case A: Empty AVCC on keyframe -> 0 packets (no orphan SPS/PPS)
    {
        MediaFrame f;
        f.is_keyframe = true;
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Case B: Incomplete 3-byte length prefix
    {
        MediaFrame f;
        f.avcc_payload = {0x00, 0x00, 0x01};
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Case C: Zero-length NALU prefix + 0xFFFFFFFF overflow length prefix
    {
        MediaFrame f;
        f.avcc_payload = {0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x41, 0x01};
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Case D: Valid first NALU followed by truncated second NALU -> first NALU emitted with M=1, stops safely
    {
        H264RtpPacketizer pkt(2u, 96, 0, 1400);
        MediaFrame f;
        f.is_keyframe = false;
        f.pts_90k = 4500;
        AppendAvccNaluVec(f.avcc_payload, {0x41, 0x9A, 0x01, 0x02});
        // Append truncated second NALU claiming 500 bytes but only 3 bytes present
        f.avcc_payload.insert(f.avcc_payload.end(), {0x00, 0x00, 0x01, 0xF4, 0x41, 0xAA, 0xBB});

        std::vector<std::vector<uint8_t>> out;
        pkt.PacketizeFrame(f, sps, pps, [&](const uint8_t* d, size_t n) {
            out.emplace_back(d, d + n);
            return true;
        });
        EXPECT_EQ(out.size(), static_cast<size_t>(1));
        if (out.size() == 1) {
            RtpPacketView v;
            EXPECT_TRUE(ParseRtpPacket(out[0].data(), out[0].size(), v));
            EXPECT_TRUE(v.marker);
            EXPECT_EQ(v.payload_len, static_cast<size_t>(4));
        }
    }
}

// 5. End-to-end B-frame pipeline: PsDemuxer -> MediaSource -> H264RtpPacketizer uses pts_90k (not dts_90k)
void TestBFramePipelineUsesPts90k() {
    struct PacketizingSink : public MediaSink {
        H264RtpPacketizer packetizer{0xCAFEBABEu, 96, 0, 1400};
        std::vector<uint8_t> sps;
        std::vector<uint8_t> pps;
        std::vector<uint32_t> frame_end_timestamps;

        void OnSequenceHeader(const std::vector<uint8_t>& s, const std::vector<uint8_t>& p) override {
            sps = s;
            pps = p;
        }
        void OnVideoFrame(const MediaFramePtr& frame) override {
            packetizer.PacketizeFrame(*frame, sps, pps, [&](const uint8_t* d, size_t n) {
                RtpPacketView v;
                if (ParseRtpPacket(d, n, v) && v.marker) {
                    frame_end_timestamps.push_back(v.timestamp);
                }
                return true;
            });
        }
        void OnStreamReady() override {}
        void OnStreamError(int, const char*) override {}
    };

    MediaSource src;
    PacketizingSink sink;
    src.AddSink(&sink);

    PsDemuxer demuxer([&](const PsVideoFrame& f) {
        src.PushAnnexBFrame(f.pts_ms, f.dts_ms,
                            f.annexb_data.data(), f.annexb_data.size(),
                            f.pts_90k, f.dts_90k);
    });

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    // 4-frame IPBB pattern with non-ms-exact 90kHz ticks (+3003 ticks/frame, 29.97fps)
    // Decode order: I(pts=3003,dts=3003), P(pts=12012,dts=6006), B1(pts=6006,dts=9009), B2(pts=9009,dts=12012)
    // Note: first_mb_in_slice=0 for all slices (0x88 / 0x9A starts with MSB=1 -> ue(0)=0)
    const auto au_i  = MakeAnnexB({sps, pps, {0x65, 0x88, 0x84, 0x01}});
    const auto au_p  = MakeAnnexB({{0x41, 0x9A, 0x01, 0x02}});
    const auto au_b1 = MakeAnnexB({{0x01, 0x9A, 0x03, 0x04}});
    const auto au_b2 = MakeAnnexB({{0x01, 0x9A, 0x05, 0x06}});

    const auto pes_i  = gb28181_test::BuildPes(0xE0, 3003, 3003, au_i);
    const auto pes_p  = gb28181_test::BuildPes(0xE0, 12012, 6006, au_p);
    const auto pes_b1 = gb28181_test::BuildPes(0xE0, 6006, 9009, au_b1);
    const auto pes_b2 = gb28181_test::BuildPes(0xE0, 9009, 12012, au_b2);

    demuxer.Feed(pes_i.data(), pes_i.size());
    demuxer.Feed(pes_p.data(), pes_p.size());
    demuxer.Feed(pes_b1.data(), pes_b1.size());
    demuxer.Feed(pes_b2.data(), pes_b2.size());
    demuxer.Flush();

    EXPECT_EQ(sink.frame_end_timestamps.size(), static_cast<size_t>(4));
    if (sink.frame_end_timestamps.size() == 4) {
        EXPECT_EQ(sink.frame_end_timestamps[0], 3003u);
        EXPECT_EQ(sink.frame_end_timestamps[1], 12012u); // P presentation timestamp > DTS (6006)
        EXPECT_EQ(sink.frame_end_timestamps[2], 6006u);  // B1 presentation timestamp < DTS (9009)
        EXPECT_EQ(sink.frame_end_timestamps[3], 9009u);  // B2 presentation timestamp < DTS (12012)
    }
}

} // namespace

int main() {
    TestSingleNaluBoundaryAndInterleaved();
    TestFuA3000ByteReassemblyInlineSpsPpsAndSeqWrap();
    TestMultiNaluAuMarkerOnlyOnFinalPacket();
    TestTruncatedAndMalformedAvccSafety();
    TestBFramePipelineUsesPts90k();

    if (g_failures == 0) {
        std::printf("ALL test_h264_rtp_packetizer PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_h264_rtp_packetizer FAILED with %d failure(s)\n", g_failures);
    return 1;
}
