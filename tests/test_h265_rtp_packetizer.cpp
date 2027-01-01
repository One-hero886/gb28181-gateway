#include "demux/h264_utils.h"
#include "demux/ps_demuxer.h"
#include "media/media_source.h"
#include "ps_test_helpers.h"
#include "rtp/rtp_packet.h"
#include "rtsp/h265_rtp_packetizer.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                               \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failures;                                                               \
        }                                                                               \
    } while (0)

#define EXPECT_EQ(a, b)                                                                 \
    do {                                                                                \
        const auto lhs_ = (a);                                                          \
        const auto rhs_ = (b);                                                          \
        if (!(lhs_ == rhs_)) {                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
            ++g_failures;                                                               \
        }                                                                               \
    } while (0)

using gb28181::H265RtpPacketizer;
using gb28181::MediaFrame;
using gb28181::MediaFramePtr;
using gb28181::MediaSink;
using gb28181::MediaSource;
using gb28181::ParseRtpPacket;
using gb28181::PsCodecType;
using gb28181::PsDemuxer;
using gb28181::PsVideoFrame;
using gb28181::RtpPacketView;
using gb28181::VideoCodec;
using gb28181::VideoConfig;

void AppendLenNalu(std::vector<uint8_t>& out, const std::vector<uint8_t>& nalu) {
    gb28181::AppendAvccNalu(out, nalu.data(), nalu.size());
}

std::vector<uint8_t> MakeDeterministicHevcNalu(uint8_t h0, uint8_t h1, size_t len) {
    std::vector<uint8_t> nalu(len);
    nalu[0] = h0;
    nalu[1] = h1;
    for (size_t i = 2; i < len; ++i) {
        nalu[i] = static_cast<uint8_t>((i * 41u + 17u) & 0xFFu);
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

// 1. Single NALU (<= 1400B) & exact 1400B/1401B boundary + non-keyframe skips VPS/SPS/PPS
void TestSingleNaluAndBoundary() {
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x40};

    H265RtpPacketizer pkt(/*ssrc=*/0x11223344u, /*pt=*/96, /*initial_seq=*/100, /*mtu=*/1400);

    // Non-keyframe exact 1400B TRAIL_N (type=0, h0=0x00, h1=0x01) -> 1 Single NALU packet, M=1, NO inline params
    const auto trail_1400 = MakeDeterministicHevcNalu(0x00, 0x01, 1400);
    MediaFrame f;
    f.codec = VideoCodec::H265;
    f.is_keyframe = false;
    f.pts_90k = 9000;
    AppendLenNalu(f.avcc_payload, trail_1400);

    std::vector<std::vector<uint8_t>> packets;
    pkt.PacketizeFrame(f, vps, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });

    EXPECT_EQ(packets.size(), static_cast<size_t>(1));
    if (packets.size() == 1) {
        RtpPacketView v;
        EXPECT_TRUE(ParseRtpPacket(packets[0].data(), packets[0].size(), v));
        EXPECT_EQ(v.version, static_cast<uint8_t>(2));
        EXPECT_EQ(v.payload_type, static_cast<uint8_t>(96));
        EXPECT_EQ(v.seq, static_cast<uint16_t>(100));
        EXPECT_EQ(v.timestamp, 9000u);
        EXPECT_EQ(v.ssrc, 0x11223344u);
        EXPECT_TRUE(v.marker);
        EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == trail_1400);
    }

    // Exact 1401B NALU -> FU (Type=49) splits into 2 packets (1397 + 2 body bytes)
    const auto trail_1401 = MakeDeterministicHevcNalu(0x02, 0x01, 1401);
    MediaFrame f2;
    f2.codec = VideoCodec::H265;
    f2.is_keyframe = false;
    f2.pts_90k = 12600;
    AppendLenNalu(f2.avcc_payload, trail_1401);

    packets.clear();
    pkt.PacketizeFrame(f2, vps, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });
    EXPECT_EQ(packets.size(), static_cast<size_t>(2));
}

// 2. SPEC-v3 F2: 3000B IDR_W_RADL FU (Type=49, 3 fragments), inline VPS/SPS/PPS,
//    byte-for-byte reassembly, seq 65534->0 wrap, and non-zero LayerId/TID preservation
void TestFu3000ByteReassemblyInlineParamsAndSeqWrap() {
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0x80};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x72, 0xB4, 0x40};
    // IDR_W_RADL (type=19): h0 = (19<<1) = 0x26, h1 = 0x01
    const auto idr_3000 = MakeDeterministicHevcNalu(0x26, 0x01, 3000);

    // 6 packets total (VPS, SPS, PPS, FU#1, FU#2, FU#3) wrapping seq 65534 -> 65535 -> 0 -> 1 -> 2 -> 3
    H265RtpPacketizer pkt(/*ssrc=*/0xAABBCCDDu, /*pt=*/96, /*initial_seq=*/65534, /*mtu=*/1400);

    MediaFrame f_idr;
    f_idr.codec = VideoCodec::H265;
    f_idr.is_keyframe = true;
    f_idr.pts_90k = 0x100000007LL; // 32-bit RTP timestamp wrap -> 7
    AppendLenNalu(f_idr.avcc_payload, idr_3000);

    std::vector<std::vector<uint8_t>> packets;
    pkt.PacketizeFrame(f_idr, vps, sps, pps, [&](const uint8_t* data, size_t len) {
        packets.emplace_back(data, data + len);
        return true;
    });

    EXPECT_EQ(packets.size(), static_cast<size_t>(6));
    if (packets.size() != 6) {
        return;
    }

    const uint16_t expected_seqs[6] = {65534, 65535, 0, 1, 2, 3};
    std::vector<uint8_t> reassembled;

    for (size_t i = 0; i < 6; ++i) {
        RtpPacketView v;
        EXPECT_TRUE(ParseRtpPacket(packets[i].data(), packets[i].size(), v));
        EXPECT_EQ(v.seq, expected_seqs[i]);
        EXPECT_EQ(v.timestamp, 7u);
        EXPECT_EQ(v.ssrc, 0xAABBCCDDu);
        EXPECT_EQ(v.payload_type, static_cast<uint8_t>(96));
        EXPECT_EQ(v.marker, (i == 5)); // ONLY last packet of AU has Marker=1!

        if (i == 0) {
            EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == vps);
        } else if (i == 1) {
            EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == sps);
        } else if (i == 2) {
            EXPECT_TRUE(std::vector<uint8_t>(v.payload, v.payload + v.payload_len) == pps);
        } else {
            EXPECT_TRUE(v.payload_len > 3);
            const uint8_t fu0 = v.payload[0];
            const uint8_t fu1 = v.payload[1];
            const uint8_t fu2 = v.payload[2];
            EXPECT_EQ(fu0, static_cast<uint8_t>(0x62)); // (0x26 & 0x81) | (49 << 1)
            EXPECT_EQ(fu1, static_cast<uint8_t>(0x01));
            if (i == 3) {
                EXPECT_EQ(fu2, static_cast<uint8_t>(0x93)); // S=1, E=0, Type=19
                EXPECT_EQ(v.payload_len, static_cast<size_t>(1400));
                const uint8_t orig_h0 = static_cast<uint8_t>((fu0 & 0x81u) | ((fu2 & 0x3Fu) << 1));
                reassembled.push_back(orig_h0);
                reassembled.push_back(fu1);
            } else if (i == 4) {
                EXPECT_EQ(fu2, static_cast<uint8_t>(0x13)); // S=0, E=0, Type=19
                EXPECT_EQ(v.payload_len, static_cast<size_t>(1400));
            } else {
                EXPECT_EQ(fu2, static_cast<uint8_t>(0x53)); // S=0, E=1, Type=19
                EXPECT_EQ(v.payload_len, static_cast<size_t>(3 + 204));
            }
            reassembled.insert(reassembled.end(), v.payload + 3, v.payload + v.payload_len);
        }
    }

    EXPECT_EQ(reassembled.size(), idr_3000.size());
    EXPECT_TRUE(reassembled == idr_3000);
    EXPECT_EQ(pkt.next_seq(), static_cast<uint16_t>(4));

    // Non-zero LayerId MSB (bit 0 of h0 = 1) + TID=5 (h1=0x05) on CRA_NUT (type=21 -> 0x2B, 0x05)
    {
        const auto cra_2000 = MakeDeterministicHevcNalu(0x2B, 0x05, 2000);
        MediaFrame f_cra;
        f_cra.codec = VideoCodec::H265;
        f_cra.is_keyframe = true;
        f_cra.pts_90k = 18000;
        AppendLenNalu(f_cra.avcc_payload, cra_2000);

        std::vector<std::vector<uint8_t>> cra_pkts;
        pkt.PacketizeFrame(f_cra, vps, sps, pps, [&](const uint8_t* data, size_t len) {
            cra_pkts.emplace_back(data, data + len);
            return true;
        });
        // VPS + SPS + PPS + 2 FU packets = 5
        EXPECT_EQ(cra_pkts.size(), static_cast<size_t>(5));
        if (cra_pkts.size() == 5) {
            std::vector<uint8_t> rec;
            for (size_t i = 3; i < 5; ++i) {
                RtpPacketView v;
                EXPECT_TRUE(ParseRtpPacket(cra_pkts[i].data(), cra_pkts[i].size(), v));
                EXPECT_EQ(v.payload[0], static_cast<uint8_t>(0x63)); // (0x2B & 0x81) | (49 << 1)
                EXPECT_EQ(v.payload[1], static_cast<uint8_t>(0x05));
                if (i == 3) {
                    EXPECT_EQ(v.payload[2], static_cast<uint8_t>(0x80u | 21u));
                    rec.push_back(static_cast<uint8_t>((v.payload[0] & 0x81u) | ((v.payload[2] & 0x3Fu) << 1)));
                    rec.push_back(v.payload[1]);
                } else {
                    EXPECT_EQ(v.payload[2], static_cast<uint8_t>(0x40u | 21u));
                    EXPECT_TRUE(v.marker);
                }
                rec.insert(rec.end(), v.payload + 3, v.payload + v.payload_len);
            }
            EXPECT_TRUE(rec == cra_2000);
        }
    }

    // Early-stop safety: returning false on packet #4 (first FU fragment) halts immediately
    size_t early_count = 0;
    const uint16_t seq_before = pkt.next_seq();
    pkt.PacketizeFrame(f_idr, vps, sps, pps, [&](const uint8_t*, size_t) {
        ++early_count;
        return early_count < 4;
    });
    EXPECT_EQ(early_count, static_cast<size_t>(4));
    EXPECT_EQ(pkt.next_seq(), static_cast<uint16_t>(seq_before + 4));
}

// 3. Multi-NALU AU: only final packet of final NALU gets Marker=1
void TestMultiNaluAuMarkerOnlyOnFinalPacket() {
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x40};

    H265RtpPacketizer pkt(0x01020304u, 96, 10, 1400);
    MediaFrame frame;
    frame.codec = VideoCodec::H265;
    frame.is_keyframe = true;
    frame.pts_90k = 18000;
    // PREFIX_SEI(39) + large IDR slice 1 (2000B -> 2 FU) + IDR slice 2 (200B -> Single NALU)
    AppendLenNalu(frame.avcc_payload, MakeDeterministicHevcNalu(0x4E, 0x01, 20));
    AppendLenNalu(frame.avcc_payload, MakeDeterministicHevcNalu(0x26, 0x01, 2000));
    AppendLenNalu(frame.avcc_payload, MakeDeterministicHevcNalu(0x26, 0x01, 200));

    std::vector<std::vector<uint8_t>> raw;
    pkt.PacketizeFrame(frame, vps, sps, pps, [&](const uint8_t* data, size_t len) {
        raw.emplace_back(data, data + len);
        return true;
    });
    // VPS(1) + SPS(1) + PPS(1) + SEI(1) + IDR1(2) + IDR2(1) = 7 packets
    EXPECT_EQ(raw.size(), static_cast<size_t>(7));
    for (size_t i = 0; i < raw.size(); ++i) {
        RtpPacketView v;
        EXPECT_TRUE(ParseRtpPacket(raw[i].data(), raw[i].size(), v));
        EXPECT_EQ(v.marker, (i + 1 == raw.size()));
    }
}

// 4. Truncated / malformed / <2B NALU bounds safety (no OOB under ASan, no orphan VPS/SPS/PPS)
void TestTruncatedAndMalformedPayloadSafety() {
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x40};

    H265RtpPacketizer tiny_mtu_pkt(1u, 96, 0, /*max_rtp_payload_size=*/1);
    EXPECT_TRUE(tiny_mtu_pkt.max_rtp_payload_size() >= H265RtpPacketizer::kMinRtpPayloadSize);

    auto count_packets = [&](const MediaFrame& f) {
        std::vector<std::vector<uint8_t>> out;
        tiny_mtu_pkt.PacketizeFrame(f, vps, sps, pps, [&](const uint8_t* d, size_t n) {
            out.emplace_back(d, d + n);
            return true;
        });
        return out;
    };

    // Empty payload on keyframe -> 0 packets (no orphan VPS/SPS/PPS)
    {
        MediaFrame f;
        f.codec = VideoCodec::H265;
        f.is_keyframe = true;
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Only 1-byte malformed HEVC NALU (< 2B header) -> skipped cleanly, 0 packets
    {
        MediaFrame f;
        f.codec = VideoCodec::H265;
        f.is_keyframe = true;
        AppendLenNalu(f.avcc_payload, {0x26});
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Truncated 3-byte length prefix & 0xFFFFFFFF overflow length
    {
        MediaFrame f;
        f.avcc_payload = {0x00, 0x00, 0x01};
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
        f.avcc_payload = {0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x26, 0x01};
        EXPECT_EQ(count_packets(f).size(), static_cast<size_t>(0));
    }
    // Valid NALU followed by truncated NALU -> valid NALU emitted with M=1, stops safely
    {
        H265RtpPacketizer pkt(2u, 96, 0, 1400);
        MediaFrame f;
        f.codec = VideoCodec::H265;
        f.is_keyframe = false;
        f.pts_90k = 4500;
        AppendLenNalu(f.avcc_payload, {0x02, 0x01, 0x80, 0x55});
        f.avcc_payload.insert(f.avcc_payload.end(), {0x00, 0x00, 0x01, 0xF4, 0x02, 0x01, 0xAA});

        std::vector<std::vector<uint8_t>> out;
        pkt.PacketizeFrame(f, vps, sps, pps, [&](const uint8_t* d, size_t n) {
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

// 5. End-to-end B-frame pipeline: PsDemuxer (H.265 PSM) -> MediaSource -> H265RtpPacketizer uses pts_90k
void TestBFramePipelineUsesPts90k() {
    struct PacketizingSink : public MediaSink {
        H265RtpPacketizer packetizer{0xCAFEBABEu, 96, 0, 1400};
        VideoConfig cfg;
        std::vector<uint32_t> frame_end_timestamps;

        void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {}
        void OnVideoConfig(const VideoConfig& c) override { cfg = c; }
        void OnVideoFrame(const MediaFramePtr& frame) override {
            packetizer.PacketizeFrame(*frame, cfg.vps, cfg.sps, cfg.pps, [&](const uint8_t* d, size_t n) {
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
        const VideoCodec vc = (f.codec == PsCodecType::H265) ? VideoCodec::H265 : VideoCodec::H264;
        src.PushAnnexBFrame(f.pts_ms, f.dts_ms,
                            f.annexb_data.data(), f.annexb_data.size(),
                            f.pts_90k, f.dts_90k, vc);
    });

    const std::vector<uint8_t> psm_h265 = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04,
        0x24, 0xE0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x40};
    const auto au_i  = MakeAnnexB({vps, sps, pps, {0x26, 0x01, 0x80, 0x01}});
    const auto au_p  = MakeAnnexB({{0x02, 0x01, 0x80, 0x02}});
    const auto au_b1 = MakeAnnexB({{0x00, 0x01, 0x80, 0x03}});
    const auto au_b2 = MakeAnnexB({{0x00, 0x01, 0x80, 0x04}});

    demuxer.Feed(psm_h265.data(), psm_h265.size());
    for (const auto& pes : {
             gb28181_test::BuildPes(0xE0, 3003, 3003, au_i),
             gb28181_test::BuildPes(0xE0, 12012, 6006, au_p),
             gb28181_test::BuildPes(0xE0, 6006, 9009, au_b1),
             gb28181_test::BuildPes(0xE0, 9009, 12012, au_b2),
         }) {
        demuxer.Feed(pes.data(), pes.size());
    }
    demuxer.Flush();

    EXPECT_EQ(sink.frame_end_timestamps.size(), static_cast<size_t>(4));
    if (sink.frame_end_timestamps.size() == 4) {
        EXPECT_EQ(sink.frame_end_timestamps[0], 3003u);
        EXPECT_EQ(sink.frame_end_timestamps[1], 12012u);
        EXPECT_EQ(sink.frame_end_timestamps[2], 6006u);
        EXPECT_EQ(sink.frame_end_timestamps[3], 9009u);
    }
}

} // namespace

int main() {
    TestSingleNaluAndBoundary();
    TestFu3000ByteReassemblyInlineParamsAndSeqWrap();
    TestMultiNaluAuMarkerOnlyOnFinalPacket();
    TestTruncatedAndMalformedPayloadSafety();
    TestBFramePipelineUsesPts90k();

    if (g_failures == 0) {
        std::printf("ALL test_h265_rtp_packetizer PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_h265_rtp_packetizer FAILED with %d failure(s)\n", g_failures);
    return 1;
}
