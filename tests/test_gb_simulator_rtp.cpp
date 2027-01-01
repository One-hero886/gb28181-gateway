#include "ps_rtp_packetizer.h"
#include "rtp/rtp_packet.h"
#include "rtp/rtp_reorder.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>

using gb28181::ApplyDeterministicRtpFaults;
using gb28181::PacketizePsPackToRtp;
using gb28181::ParseRtpPacket;
using gb28181::RtpFaultConfig;
using gb28181::RtpPacketView;
using gb28181::RtpReorderBuffer;
using gb28181::SplitPsIntoPacks;

namespace {

std::vector<uint8_t> MakeDummyPack(uint8_t tag, size_t payload_bytes) {
    std::vector<uint8_t> pack = {0x00, 0x00, 0x01, 0xBA, 0x44, 0x00, 0x04,
                                 0x00, 0x04, 0x01, 0x86, 0x66, 0xCF, 0xF8};
    pack.reserve(pack.size() + payload_bytes);
    for (size_t i = 0; i < payload_bytes; ++i) {
        pack.push_back(static_cast<uint8_t>((tag + i) & 0xFFu));
    }
    return pack;
}

} // namespace

int main() {
    // 1. SplitPsIntoPacks ignores leading garbage and splits strictly on 00 00 01 BA
    {
        const auto p1 = MakeDummyPack(0x10, 32);
        const auto p2 = MakeDummyPack(0x40, 48);
        const auto p3 = MakeDummyPack(0x80, 16);

        std::vector<uint8_t> stream = {0xFF, 0x00, 0x01, 0xAA};
        stream.insert(stream.end(), p1.begin(), p1.end());
        stream.insert(stream.end(), p2.begin(), p2.end());
        stream.insert(stream.end(), p3.begin(), p3.end());

        const auto packs = SplitPsIntoPacks(stream.data(), stream.size());
        assert(packs.size() == 3);
        assert(packs[0] == p1);
        assert(packs[1] == p2);
        assert(packs[2] == p3);
        assert(SplitPsIntoPacks(nullptr, 0).empty());
    }

    // 2. PacketizePsPackToRtp: 16-bit seq wrap-around (65534 -> 65535 -> 0), Marker on last packet
    {
        const auto pack = MakeDummyPack(0x21, 2986); // total 3000 bytes
        assert(pack.size() == 3000);
        uint16_t seq = 65534;
        const uint32_t ssrc = 0x05F5E101u;
        const uint32_t ts = 90000u;

        const auto pkts = PacketizePsPackToRtp(pack.data(), pack.size(), ssrc, seq, ts, 96, 1000);
        assert(pkts.size() == 3);
        assert(seq == 1);

        std::vector<uint8_t> reassembled;
        const uint16_t expected_seqs[3] = {65534, 65535, 0};
        for (size_t i = 0; i < 3; ++i) {
            RtpPacketView v{};
            assert(ParseRtpPacket(pkts[i].data(), pkts[i].size(), v));
            assert(v.version == 2);
            assert(v.payload_type == 96);
            assert(v.ssrc == ssrc);
            assert(v.timestamp == ts);
            assert(v.seq == expected_seqs[i]);
            assert(v.marker == (i == 2));
            assert(v.payload_len == 1000);
            reassembled.insert(reassembled.end(), v.payload, v.payload + v.payload_len);
        }
        assert(reassembled == pack);
    }

    // 3. Deterministic fixed-seed reorder + 65535->0 wrap-around recovered cleanly by RtpReorderBuffer
    {
        uint16_t seq = 65520;
        std::vector<std::vector<uint8_t>> original_pkts;
        std::vector<uint8_t> expected_stream;
        for (int i = 0; i < 20; ++i) {
            const auto pack = MakeDummyPack(static_cast<uint8_t>(i * 7), 3986); // 4000B -> 4 pkts each
            expected_stream.insert(expected_stream.end(), pack.begin(), pack.end());
            auto pkts = PacketizePsPackToRtp(
                pack.data(), pack.size(), 0x05F5E101u, seq, static_cast<uint32_t>(i * 3600), 96, 1000);
            original_pkts.insert(original_pkts.end(), pkts.begin(), pkts.end());
        }
        assert(original_pkts.size() == 80); // seq 65520..65535, 0..63

        RtpFaultConfig cfg{};
        cfg.reorder_pct = 15;
        cfg.loss_pct = 0;
        cfg.seed = 42;
        const auto run1 = ApplyDeterministicRtpFaults(original_pkts, cfg);
        const auto run2 = ApplyDeterministicRtpFaults(original_pkts, cfg);
        assert(run1 == run2);
        assert(run1.size() == original_pkts.size());
        assert(run1 != original_pkts);

        RtpFaultConfig other_seed = cfg;
        other_seed.seed = 99;
        const auto run3 = ApplyDeterministicRtpFaults(original_pkts, other_seed);
        assert(run3 != run1);

        std::vector<uint8_t> recovered;
        RtpReorderBuffer reorder(
            [&](uint16_t, uint32_t, const uint8_t* payload, size_t len) {
                recovered.insert(recovered.end(), payload, payload + len);
            },
            64,
            40);
        uint64_t now_ms = 1000;
        for (const auto& raw : run1) {
            RtpPacketView v{};
            assert(ParseRtpPacket(raw.data(), raw.size(), v));
            reorder.Push(v, now_ms);
            now_ms += 1;
        }
        reorder.Flush();
        assert(reorder.stats().wrap_arounds == 1);
        assert(reorder.stats().reordered_recovered > 0);
        assert(reorder.stats().lost_packets == 0);
        assert(recovered == expected_stream);
    }

    // 4. Deterministic fixed-seed packet loss
    {
        uint16_t seq = 100;
        const auto pack = MakeDummyPack(0x55, 49986); // 50000B -> 50 pkts
        const auto original_pkts = PacketizePsPackToRtp(pack.data(), pack.size(), 100000001u, seq, 3600, 96, 1000);
        assert(original_pkts.size() == 50);

        RtpFaultConfig cfg{};
        cfg.reorder_pct = 0;
        cfg.loss_pct = 20;
        cfg.seed = 42;
        const auto loss1 = ApplyDeterministicRtpFaults(original_pkts, cfg);
        const auto loss2 = ApplyDeterministicRtpFaults(original_pkts, cfg);
        assert(loss1 == loss2);
        assert(!loss1.empty() && loss1.size() < original_pkts.size());
    }

    // 5. OffsetPsPackPesTimestamps shifts both PTS and DTS (mod 2^33) preserving exact B-frame CTS
    {
        // Spec C2 video PES with PTS=52200, DTS=45000 (CTS=7200)
        std::vector<uint8_t> pes = {
            0x00, 0x00, 0x01, 0xE0, 0x00, 0x13, 0x80, 0xC0, 0x0A,
            0x31, 0x00, 0x03, 0x97, 0xD1, // PTS = 52200
            0x11, 0x00, 0x03, 0x5F, 0x91, // DTS = 45000
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88
        };
        gb28181::OffsetPsPackPesTimestamps(pes, 900000);
        auto decode_ts = [](const uint8_t* p) -> int64_t {
            uint64_t ts = 0;
            ts |= (static_cast<uint64_t>(p[0] & 0x0Eu) << 29);
            ts |= (static_cast<uint64_t>(p[1]) << 22);
            ts |= (static_cast<uint64_t>(p[2] & 0xFEu) << 14);
            ts |= (static_cast<uint64_t>(p[3]) << 7);
            ts |= (static_cast<uint64_t>(p[4] & 0xFEu) >> 1);
            return static_cast<int64_t>(ts);
        };
        assert((pes[9] & 0xF0u) == 0x30u);
        assert((pes[14] & 0xF0u) == 0x10u);
        assert(decode_ts(&pes[9]) == 952200);
        assert(decode_ts(&pes[14]) == 945000);

        // 5b. 33-bit wrap-around + PTS-only (flags=0x02) shifting
        constexpr int64_t kMod33 = int64_t{1} << 33;
        std::vector<uint8_t> pts_only_wrap = {
            0x00, 0x00, 0x01, 0xE0, 0x00, 0x0E, 0x80, 0x80, 0x05,
            0x2F, 0xFF, 0xFF, 0xFF, 0xFF, // PTS = 2^33 - 1
            0x00, 0x00, 0x00, 0x01, 0x41, 0x9A
        };
        assert(decode_ts(&pts_only_wrap[9]) == kMod33 - 1);
        gb28181::OffsetPsPackPesTimestamps(pts_only_wrap, 3601);
        assert((pts_only_wrap[9] & 0xF0u) == 0x20u);
        assert(decode_ts(&pts_only_wrap[9]) == 3600);

        // 5c. ComputePsLoopDuration90k measures source DTS span independently of playback fps
        std::vector<uint8_t> pack1 = {
            0x00, 0x00, 0x01, 0xE0, 0x00, 0x13, 0x80, 0xC0, 0x0A,
            0x31, 0x00, 0x03, 0x97, 0xD1, // PTS = 52200
            0x11, 0x00, 0x03, 0x5F, 0x91, // DTS = 45000
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88
        };
        std::vector<uint8_t> pack2 = pack1;
        gb28181::OffsetPsPackPesTimestamps(pack2, 3600); // DTS = 48600
        std::vector<uint8_t> pack3 = pack1;
        gb28181::OffsetPsPackPesTimestamps(pack3, 7200); // DTS = 52200
        assert(gb28181::ComputePsLoopDuration90k({pack1, pack2, pack3}, 1500) == 10800);

        // 5d. Audio PES (0xC0, PTS-only) in the same pack is offset in lock-step with
        // video PES: constant video->audio PTS delta across the offset.
        {
            std::vector<uint8_t> av_pack = {
                0x00, 0x00, 0x01, 0xE0, 0x00, 0x13, 0x80, 0xC0, 0x0A,
                0x31, 0x00, 0x03, 0x97, 0xD1, // video PTS = 52200
                0x11, 0x00, 0x03, 0x5F, 0x91, // video DTS = 45000
                0x00, 0x00, 0x00, 0x01, 0x65, 0x88,
                0x00, 0x00, 0x01, 0xC0, 0x00, 0x0A, 0x80, 0x80, 0x05,
                0x21, 0x00, 0x03, 0x64, 0x41, // audio PTS = 45600
                0x11, 0x22
            };
            const int64_t av_delta_before = decode_ts(&av_pack[34]) - decode_ts(&av_pack[9]);
            gb28181::OffsetPsPackPesTimestamps(av_pack, 900000);
            assert(decode_ts(&av_pack[9]) == 952200);  // video PTS = 52200 + 900000
            assert(decode_ts(&av_pack[14]) == 945000); // video DTS = 45000 + 900000
            assert(decode_ts(&av_pack[34]) == 945600); // audio PTS = 45600 + 900000
            assert(decode_ts(&av_pack[34]) - decode_ts(&av_pack[9]) == av_delta_before);
        }

        // 5e. Audio and video wrap 2^33 together: constant A/V delta preserved across
        // the wrap, so looped playback stays A/V synced near the 33-bit boundary.
        {
            std::vector<uint8_t> av_wrap = {
                0x00, 0x00, 0x01, 0xE0, 0x00, 0x0E, 0x80, 0x80, 0x05,
                0x2F, 0xFF, 0xFF, 0xFF, 0xFF, // video PTS = 2^33 - 1
                0x00, 0x00, 0x00, 0x01, 0x41, 0x9A,
                0x00, 0x00, 0x01, 0xC0, 0x00, 0x0A, 0x80, 0x80, 0x05,
                0x2F, 0xFF, 0xFF, 0xFF, 0xFD, // audio PTS = 2^33 - 2
                0x33, 0x44
            };
            assert(decode_ts(&av_wrap[9]) == kMod33 - 1);
            assert(decode_ts(&av_wrap[29]) == kMod33 - 2);
            gb28181::OffsetPsPackPesTimestamps(av_wrap, 3600);
            assert(decode_ts(&av_wrap[9]) == 3599);  // (2^33 - 1 + 3600) mod 2^33
            assert(decode_ts(&av_wrap[29]) == 3598); // (2^33 - 2 + 3600) mod 2^33
            assert(decode_ts(&av_wrap[29]) - decode_ts(&av_wrap[9]) == -1);
        }
    }

    std::cout << "test_gb_simulator_rtp PASSED\n";
    return 0;
}
