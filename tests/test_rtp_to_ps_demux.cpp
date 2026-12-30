#include "demux/h264_utils.h"
#include "demux/ps_demuxer.h"
#include "ps_test_helpers.h"
#include "rtp/rtp_packet.h"
#include "rtp/rtp_reorder.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace gb28181;
using namespace gb28181_test;

namespace {

std::vector<uint8_t> BuildRtpPacket(uint16_t seq, uint32_t ts, uint32_t ssrc,
                                    const uint8_t* payload, size_t payload_len) {
    std::vector<uint8_t> pkt(12 + payload_len);
    pkt[0] = 0x80; // V=2
    pkt[1] = 96;   // PT=96 (PS)
    pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
    pkt[3] = static_cast<uint8_t>(seq & 0xFF);
    pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
    pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
    pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
    pkt[7] = static_cast<uint8_t>(ts & 0xFF);
    pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    pkt[11] = static_cast<uint8_t>(ssrc & 0xFF);
    std::copy(payload, payload + payload_len, pkt.begin() + 12);
    return pkt;
}

struct DecodedOutput {
    int64_t pts_90k{0};
    int64_t pts_ms{0};
    H264AvccFrame avcc;
};

// Seam 3: ParseRtpPacket -> RtpReorderBuffer (wrap-around + reorder + dup) -> PsDemuxer -> AnnexBToAvcc
void TestReorderedWrappedRtpToPsToAvcc() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    std::vector<uint8_t> f0_es = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80, 0xCC, 0xB2,
        0x00, 0x00, 0x01, 0x06, 0x05, 0xAA,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84
    };
    for (int i = 0; i < 40; ++i) {
        f0_es.push_back(static_cast<uint8_t>(0xA0 + (i % 16)));
    }

    // Frame 1: multi-slice P-frame + torn start code "00 00" at PES tail
    std::vector<uint8_t> f1_pes_payload = {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x11, 0x22,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x22, 0x33, 0x44,
        0x00, 0x00
    };
    // Frame 2: completes torn start code "00 01 41 9A ..."
    std::vector<uint8_t> f2_pes_payload = {
        0x00, 0x01, 0x41, 0x9A, 0x55, 0x66, 0x77
    };
    // Frame 3: AUD + SPS + PPS + IDR
    std::vector<uint8_t> f3_es = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0xF0,
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80, 0xCC, 0xB2,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x99
    };
    std::vector<uint8_t> f4_es = {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0xAA, 0xBB
    };

    std::vector<uint8_t> ps_stream;
    AppendBytes(ps_stream, SpecC1PackHeader());
    AppendBytes(ps_stream, SpecC1SystemHeader());
    AppendBytes(ps_stream, SpecC1Psm());
    AppendBytes(ps_stream, BuildPes(0xE0, 9000, std::nullopt, f0_es, /*zero_length=*/true));
    AppendBytes(ps_stream, BuildPes(0xC0, 9000, std::nullopt, {0x00, 0x00, 0x01, 0x65, 0x88}));
    AppendBytes(ps_stream, {0x00, 0x00, 0x01, 0xBE, 0x00, 0x03, 0xFF, 0xFF, 0xFF});
    AppendBytes(ps_stream, SpecC1PackHeader());
    AppendBytes(ps_stream, BuildPes(0xE0, 12600, std::nullopt, f1_pes_payload));
    AppendBytes(ps_stream, BuildPes(0xE0, 16200, std::nullopt, f2_pes_payload));
    AppendBytes(ps_stream, SpecC1PackHeader());
    AppendBytes(ps_stream, BuildPes(0xE0, 19800, std::nullopt, f3_es));
    AppendBytes(ps_stream, BuildPes(0xE0, 23400, std::nullopt, f4_es));

    // Packetize into 23-byte RTP chunks starting at seq=65532 so seq wraps 65535 -> 0
    constexpr uint32_t kSsrc = 0x05F5E101u;
    std::vector<std::vector<uint8_t>> rtp_packets;
    uint16_t seq = 65532;
    for (size_t off = 0; off < ps_stream.size(); off += 23) {
        const size_t n = std::min<size_t>(23, ps_stream.size() - off);
        rtp_packets.push_back(BuildRtpPacket(seq++, 9000, kSsrc, ps_stream.data() + off, n));
    }
    assert(rtp_packets.size() >= 10);

    std::vector<std::vector<uint8_t>> wire = rtp_packets;
    std::swap(wire[2], wire[4]); // 65534 <-> 0
    std::swap(wire[3], wire[5]); // 65535 <-> 1
    std::swap(wire[7], wire[8]);
    wire.insert(wire.begin() + 6, rtp_packets[3]); // duplicate 65535
    wire.insert(wire.begin() + 9, rtp_packets[5]); // duplicate 1

    std::vector<DecodedOutput> outputs;
    PsDemuxer demuxer([&](const PsVideoFrame& f) {
        DecodedOutput out;
        out.pts_90k = f.pts_90k;
        out.pts_ms = f.pts_ms;
        out.avcc = AnnexBToAvcc(f.annexb_data.data(), f.annexb_data.size());
        outputs.push_back(std::move(out));
    });

    RtpReorderBuffer reorder([&](uint16_t /*seq*/, uint32_t /*ts*/,
                                 const uint8_t* payload, size_t len) {
        demuxer.Feed(payload, len);
    }, 64, 40);

    uint64_t now_ms = 1000;
    for (const auto& raw : wire) {
        RtpPacketView view;
        assert(ParseRtpPacket(raw.data(), raw.size(), view));
        assert(view.ssrc == kSsrc);
        reorder.Push(view, now_ms);
        now_ms += 2;
    }
    reorder.Flush();
    demuxer.Flush();

    assert(reorder.stats().wrap_arounds == 1);
    assert(reorder.stats().reordered_recovered >= 2);
    assert(reorder.stats().stale_or_duplicate == 2);
    assert(reorder.stats().lost_packets == 0);

    assert(demuxer.stats().audio_pes_packets == 1);
    assert(demuxer.stats().padding_packets == 1);
    assert(demuxer.stats().buffer_overflows == 0);
    assert(demuxer.stats().assembled_frames == 5);
    assert(outputs.size() == 5);

    const int64_t expected_pts[5] = {9000, 12600, 16200, 19800, 23400};
    const bool expected_kf[5] = {true, false, false, true, false};
    for (size_t i = 0; i < 5; ++i) {
        assert(outputs[i].pts_90k == expected_pts[i]);
        assert(outputs[i].pts_ms == expected_pts[i] / 90);
        assert(outputs[i].avcc.is_keyframe == expected_kf[i]);
        assert(!outputs[i].avcc.avcc_payload.empty());
    }
    assert(outputs[0].avcc.sps == sps);
    assert(outputs[0].avcc.pps == pps);
    assert(outputs[3].avcc.sps == sps);
    assert(outputs[3].avcc.pps == pps);
    assert(outputs[1].avcc.avcc_payload.size() == 16);
    assert((outputs[2].avcc.avcc_payload ==
            std::vector<uint8_t>{0x00, 0x00, 0x00, 0x05, 0x41, 0x9A, 0x55, 0x66, 0x77}));
}

// Packet loss timeout in RtpReorderBuffer followed by clean PsDemuxer resync on next IDR
void TestPacketLossTimeoutAndDemuxResync() {
    std::vector<uint8_t> ps0;
    AppendBytes(ps0, SpecC1PackHeader());
    AppendBytes(ps0, BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01, 0x02}));

    std::vector<uint8_t> ps1;
    AppendBytes(ps1, SpecC1PackHeader());
    AppendBytes(ps1, BuildPes(0xE0, 12600, std::nullopt, {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A,
        0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11
    }));

    std::vector<uint8_t> ps2;
    AppendBytes(ps2, SpecC1PackHeader());
    AppendBytes(ps2, BuildPes(0xE0, 16200, std::nullopt, {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0xEE
    }));

    constexpr uint32_t kSsrc = 0x05F5E101u;
    const auto pkt100 = BuildRtpPacket(100, 9000, kSsrc, ps0.data(), ps0.size());
    const size_t half = ps1.size() / 2;
    const auto pkt102 = BuildRtpPacket(102, 12600, kSsrc, ps1.data() + half, ps1.size() - half);
    const auto pkt103 = BuildRtpPacket(103, 16200, kSsrc, ps2.data(), ps2.size());

    std::vector<DecodedOutput> outputs;
    PsDemuxer demuxer([&](const PsVideoFrame& f) {
        DecodedOutput out;
        out.pts_90k = f.pts_90k;
        out.avcc = AnnexBToAvcc(f.annexb_data.data(), f.annexb_data.size());
        outputs.push_back(std::move(out));
    });
    RtpReorderBuffer reorder([&](uint16_t, uint32_t, const uint8_t* p, size_t n) {
        demuxer.Feed(p, n);
    }, 64, 40);

    auto push_raw = [&](const std::vector<uint8_t>& raw, uint64_t now_ms) {
        RtpPacketView view;
        assert(ParseRtpPacket(raw.data(), raw.size(), view));
        reorder.Push(view, now_ms);
    };

    push_raw(pkt100, 100);
    push_raw(pkt102, 110);
    reorder.CheckTimeout(160);
    push_raw(pkt103, 170);
    reorder.Flush();
    demuxer.Flush();

    assert(reorder.stats().lost_packets == 1);
    assert(outputs.size() >= 2);
    assert(outputs.front().pts_90k == 9000);
    assert(outputs.front().avcc.is_keyframe);
    assert(outputs.back().pts_90k == 16200);
    assert(outputs.back().avcc.is_keyframe);
    assert((outputs.back().avcc.sps == std::vector<uint8_t>{0x67, 0x42, 0xC0, 0x1F}));
    assert((outputs.back().avcc.avcc_payload ==
            std::vector<uint8_t>{0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0xEE}));
}

// Re-entrancy safety: destroying PsDemuxer inside on_video_frame_ must not UAF under ASan
void TestDemuxCallbackSelfDestruction() {
    std::unique_ptr<PsDemuxer> demuxer;
    int delivered = 0;
    demuxer = std::make_unique<PsDemuxer>([&](const PsVideoFrame&) {
        delivered++;
        demuxer.reset();
    });

    std::vector<uint8_t> stream;
    AppendBytes(stream, BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01}));
    AppendBytes(stream, BuildPes(0xE0, 12600, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02}));
    AppendBytes(stream, BuildPes(0xE0, 16200, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x03}));

    demuxer->Feed(stream.data(), stream.size());
    assert(delivered == 1);
    assert(demuxer == nullptr);
}

} // namespace

int main() {
    TestReorderedWrappedRtpToPsToAvcc();
    TestPacketLossTimeoutAndDemuxResync();
    TestDemuxCallbackSelfDestruction();
    std::printf("test_rtp_to_ps_demux: ALL PASSED\n");
    return 0;
}
