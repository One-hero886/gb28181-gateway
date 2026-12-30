#include "demux/ps_demuxer.h"
#include "ps_test_helpers.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace gb28181;
using namespace gb28181_test;

namespace {

// Spec C1: MPEG-2 Pack Header (14B) + System Header (15B) + PSM (24B) + non-zero stuffing
void TestSpecC1PackSystemAndPsm() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    const auto pack = SpecC1PackHeader(0);
    const auto pack_stuffed = SpecC1PackHeader(3);
    const auto syshdr = SpecC1SystemHeader();
    const auto psm = SpecC1Psm();
    assert(pack.size() == 14);
    assert(pack_stuffed.size() == 17);
    assert(syshdr.size() == 15);
    assert(psm.size() == 24);

    std::vector<uint8_t> stream;
    AppendBytes(stream, pack);
    AppendBytes(stream, syshdr);
    AppendBytes(stream, psm);
    AppendBytes(stream, pack_stuffed);

    demuxer.Feed(stream.data(), stream.size());
    demuxer.Flush();

    assert(demuxer.stats().pack_headers == 2);
    assert(demuxer.stats().system_headers == 1);
    assert(demuxer.stats().psm_count == 1);
    assert(demuxer.stream_map().at(0xE0) == PsCodecType::H264);
    assert(demuxer.stream_map().at(0xC0) == PsCodecType::G711A);
    assert(frames.empty());
}

// Spec C2: 20B Video PES (33-bit PTS=45000 / 500ms) + ignore Audio PES (0xC0) and H.265 (0x24)
void TestSpecC2VideoPesPtsAndIgnoreAudioAndH265() {
    const uint8_t pts_bytes[5] = {0x21, 0x00, 0x03, 0x5F, 0x91};
    const auto parsed = PsDemuxer::ParsePesTimestamp(pts_bytes, sizeof(pts_bytes));
    assert(parsed.has_value());
    assert(*parsed == 45000);
    assert(!PsDemuxer::ParsePesTimestamp(pts_bytes, 4).has_value());
    assert(!PsDemuxer::ParsePesTimestamp(nullptr, 5).has_value());
    const uint8_t bad_marker[5] = {0x20, 0x00, 0x03, 0x5F, 0x91};
    assert(!PsDemuxer::ParsePesTimestamp(bad_marker, 5).has_value());

    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    const std::vector<uint8_t> c2_video_pes = {
        0x00, 0x00, 0x01, 0xE0, 0x00, 0x0E, 0x80, 0x80, 0x05,
        0x21, 0x00, 0x03, 0x5F, 0x91,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88
    };
    assert(c2_video_pes.size() == 20);

    const auto audio_pes = BuildPes(0xC0, 45000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A});
    const std::vector<uint8_t> padding = {0x00, 0x00, 0x01, 0xBE, 0x00, 0x04, 0xFF, 0xFF, 0xFF, 0xFF};
    const std::vector<uint8_t> priv1   = {0x00, 0x00, 0x01, 0xBD, 0x00, 0x03, 0x11, 0x22, 0x33};

    std::vector<uint8_t> stream;
    AppendBytes(stream, c2_video_pes);
    AppendBytes(stream, audio_pes);
    AppendBytes(stream, padding);
    AppendBytes(stream, priv1);

    demuxer.Feed(stream.data(), stream.size());
    demuxer.Flush();

    assert(demuxer.stats().video_pes_packets == 1);
    assert(demuxer.stats().audio_pes_packets == 1);
    assert(demuxer.stats().padding_packets == 1); // Only 0xBE counted, not 0xBD
    assert(demuxer.stats().assembled_frames == 1);
    assert(frames.size() == 1);
    assert(frames[0].pts_90k == 45000);
    assert(frames[0].dts_90k == 45000);
    assert(frames[0].pts_ms == 500);
    assert(frames[0].dts_ms == 500);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88}));

    // PSM mapping 0xE0 -> H.265 (0x24): must ignore video PES safely
    std::vector<PsVideoFrame> h265_frames;
    PsDemuxer h265_demuxer([&](const PsVideoFrame& f) { h265_frames.push_back(f); });
    const std::vector<uint8_t> h265_psm = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04,
        0x24, 0xE0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const auto h265_pes = BuildPes(0xE0, 90000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF});
    h265_demuxer.Feed(h265_psm.data(), h265_psm.size());
    h265_demuxer.Feed(h265_pes.data(), h265_pes.size());
    h265_demuxer.Flush();

    assert(h265_demuxer.stream_map().at(0xE0) == PsCodecType::H265);
    assert(h265_demuxer.stats().video_pes_packets == 0);
    assert(h265_demuxer.stats().ignored_non_h264_pes == 1);
    assert(h265_frames.empty());
}

// Spec C3: Cross-PES start-code tear (00 00 | 00 01 41 9A ...) fed in 7-byte chunks
void TestSpecC3CrossPesStartCodeTear7ByteChunks() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    const auto pes1 = BuildPes(
        0xE0, 9000, std::nullopt,
        {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x11, 0x22, 0x00, 0x00}
    );
    const auto pes2 = BuildPes(
        0xE0, 12600, std::nullopt,
        {0x00, 0x01, 0x41, 0x9A, 0x24, 0x33, 0x44}
    );

    std::vector<uint8_t> stream;
    AppendBytes(stream, SpecC1PackHeader());
    AppendBytes(stream, SpecC1Psm());
    AppendBytes(stream, pes1);
    AppendBytes(stream, pes2);

    FeedInChunks(demuxer, stream, 7);
    assert(frames.size() == 1);
    demuxer.Flush();
    assert(frames.size() == 2);

    assert(frames[0].pts_90k == 9000);
    assert(frames[0].pts_ms == 100);
    assert((frames[0].annexb_data == std::vector<uint8_t>{
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x11, 0x22
    }));

    assert(frames[1].pts_90k == 12600);
    assert(frames[1].pts_ms == 140);
    assert((frames[1].annexb_data == std::vector<uint8_t>{
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x24, 0x33, 0x44
    }));
}

// Extra 1: PES_packet_length == 0 bounded by next PS start code (not internal H.264 00 00 01)
void TestExtra1ZeroLengthVideoPes() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    const std::vector<uint8_t> frame0_es = {
        0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x01, 0x68, 0xCB, 0x80,
        0x00, 0x00, 0x01, 0x65, 0x88, 0xAA, 0xBB
    };
    const std::vector<uint8_t> frame1_es = {
        0x00, 0x00, 0x01, 0x41, 0x9A, 0xCC, 0xDD
    };

    const auto pes0 = BuildPes(0xE0, 18000, std::nullopt, frame0_es, /*zero_length=*/true);
    const auto pes1 = BuildPes(0xE0, 21600, std::nullopt, frame1_es, /*zero_length=*/true);

    std::vector<uint8_t> stream;
    AppendBytes(stream, SpecC1PackHeader());
    AppendBytes(stream, pes0);
    AppendBytes(stream, SpecC1PackHeader());
    AppendBytes(stream, pes1);

    FeedInChunks(demuxer, stream, 11);
    assert(demuxer.stats().pack_headers == 2);
    assert(demuxer.stats().video_pes_packets == 1);

    demuxer.Flush();
    assert(demuxer.stats().video_pes_packets == 2);
    assert(frames.size() == 2);
    assert(frames[0].pts_90k == 18000);
    assert(frames[0].annexb_data == frame0_es);
    assert(frames[1].pts_90k == 21600);
    assert(frames[1].annexb_data == frame1_es);
}

// Extra 2: Multi-slice same AU (first_mb_in_slice != 0) does NOT split; AUD/SPS/PPS split properly
// Also tests deferred first_mb_checked when NALU header and slice header byte are split across PES chunks
void TestExtra2MultiSliceAndPrefixBoundaries() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    const std::vector<uint8_t> au0 = {
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x44, 0x22
    };
    const std::vector<uint8_t> au1 = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0xF0,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x33,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x22, 0x44
    };
    const std::vector<uint8_t> au2 = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x55
    };
    const std::vector<uint8_t> au3 = {
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x66
    };

    std::vector<uint8_t> stream;
    AppendBytes(stream, BuildPes(0xE0, 3600, std::nullopt, au0));
    AppendBytes(stream, BuildPes(0xE0, 7200, std::nullopt, au1));
    AppendBytes(stream, BuildPes(0xE0, 10800, std::nullopt, au2));
    AppendBytes(stream, BuildPes(0xE0, 14400, std::nullopt, au3));

    demuxer.Feed(stream.data(), stream.size());
    demuxer.Flush();

    assert(frames.size() == 4);
    assert(frames[0].annexb_data == au0);
    assert(frames[1].annexb_data == au1);
    assert(frames[2].annexb_data == au2);
    assert(frames[3].annexb_data == au3);

    // Split right between NALU header byte (0x41) and slice header byte (0x9A) across two PES packets
    frames.clear();
    demuxer.Reset();
    const auto p_a = BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11, 0x00, 0x00, 0x00, 0x01, 0x41});
    const auto p_b = BuildPes(0xE0, 12600, std::nullopt, {0x9A, 0x22});
    demuxer.Feed(p_a.data(), p_a.size());
    assert(frames.empty()); // Cannot confirm first_mb_in_slice until 0x9A arrives
    demuxer.Feed(p_b.data(), p_b.size());
    assert(frames.size() == 1); // Frame 0 emitted immediately once 0x9A confirms first_mb_in_slice==0
    demuxer.Flush();
    assert(frames.size() == 2);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11}));
    assert((frames[1].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22}));
}

// Extra 3: 33-bit PTS/DTS wrap-around across 2^33 produces monotonically increasing int64 PTS & DTS
void TestExtra3Pts33BitWrapAround() {
    constexpr int64_t kWrap = int64_t{1} << 33; // 8589934592

    const std::vector<uint8_t> idr = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01};
    const std::vector<uint8_t> p1  = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02};
    const std::vector<uint8_t> p2  = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x03};
    const std::vector<uint8_t> p3  = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x04};

    // Part A: PTS-only non-reordered stream strictly monotonic for both PTS and DTS across 2^33
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

        std::vector<uint8_t> stream;
        AppendBytes(stream, BuildPes(0xE0, kWrap - 7200, std::nullopt, idr));
        AppendBytes(stream, BuildPes(0xE0, kWrap - 3600, std::nullopt, p1));
        AppendBytes(stream, BuildPes(0xE0, 0, std::nullopt, p2));
        AppendBytes(stream, BuildPes(0xE0, 3600, std::nullopt, p3));

        demuxer.Feed(stream.data(), stream.size());
        demuxer.Flush();

        assert(frames.size() == 4);
        assert(frames[0].pts_90k == kWrap - 7200);
        assert(frames[1].pts_90k == kWrap - 3600);
        assert(frames[2].pts_90k == kWrap);
        assert(frames[3].pts_90k == kWrap + 3600);
        for (size_t i = 1; i < frames.size(); ++i) {
            assert(frames[i].pts_90k > frames[i - 1].pts_90k);
            assert(frames[i].dts_90k > frames[i - 1].dts_90k);
            assert(frames[i].pts_ms > frames[i - 1].pts_ms);
            assert(frames[i].dts_ms > frames[i - 1].dts_ms);
        }
        assert(frames[2].pts_ms == kWrap / 90);
    }

    // Part B: B-frame PTS/DTS pair straddling 2^33 (DTS = 2^33 - 1800, PTS = 1800 => PTS = DTS + 3600)
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

        std::vector<uint8_t> stream;
        AppendBytes(stream, BuildPes(0xE0, kWrap - 7200, std::nullopt, idr));
        AppendBytes(stream, BuildPes(0xE0, 1800, kWrap - 1800, p1));
        AppendBytes(stream, BuildPes(0xE0, 0, std::nullopt, p2));

        demuxer.Feed(stream.data(), stream.size());
        demuxer.Flush();

        assert(frames.size() == 3);
        assert(frames[1].dts_90k == kWrap - 1800);
        assert(frames[1].pts_90k == kWrap + 1800);
        assert(frames[2].dts_90k == kWrap);
        assert(frames[2].pts_90k == kWrap);
    }
}

// Extra 4: Garbage bytes (including bogus PES '10' markers with FF FF len) resync cleanly + Reset()
void TestExtra4GarbageResyncAndReset() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    // Contains fake 00 00 01 E0 FF FF 00 (bad '10' marker) which must NOT stall 64KB
    const std::vector<uint8_t> garbage1 = {
        0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x00, 0x01, 0x33, 0xFF, 0xFF,
        0x00, 0x00, 0x01, 0xE0, 0xFF, 0xFF, 0x00, 0x11, 0x22,
        0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x00, 0x33, 0x44
    };
    const auto valid1 = BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0xAA});
    const std::vector<uint8_t> bad_pes = {0x00, 0x00, 0x01, 0xE0, 0x00, 0x04, 0x80, 0x80, 0xFF, 0x00};
    const std::vector<uint8_t> garbage2(2048, 0x5A);
    const auto valid2 = BuildPes(0xE0, 12600, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0xBB});

    std::vector<uint8_t> stream;
    AppendBytes(stream, garbage1);
    AppendBytes(stream, SpecC1PackHeader());
    AppendBytes(stream, valid1);
    AppendBytes(stream, bad_pes);
    AppendBytes(stream, garbage2);
    AppendBytes(stream, valid2);

    FeedInChunks(demuxer, stream, 13);
    demuxer.Flush();

    assert(demuxer.stats().pack_headers == 1);
    assert(demuxer.stats().video_pes_packets == 2); // bad_pes not counted
    assert(frames.size() == 2);
    assert(frames[0].pts_90k == 9000);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0xAA}));
    assert(frames[1].pts_90k == 12600);
    assert((frames[1].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0xBB}));

    demuxer.Reset();
    frames.clear();
    assert(demuxer.stats().pack_headers == 0);
    assert(demuxer.stats().assembled_frames == 0);
    assert(demuxer.stream_map().empty());

    const auto after_reset = BuildPes(0xE0, 45000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88});
    demuxer.Feed(after_reset.data(), after_reset.size());
    demuxer.Flush();
    assert(frames.size() == 1);
    assert(frames[0].pts_90k == 45000);
}

// Review regressions: no PTS stealing, back-to-back start codes, dual video stream isolation, Reset inside callback
void TestReviewRegressions() {
    // 1. Missing-PTS PES followed by timestamped PES must NOT steal next frame's PTS
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, std::nullopt, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01}));
        AppendBytes(s, BuildPes(0xE0, 90000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02}));
        demuxer.Feed(s.data(), s.size());
        demuxer.Flush();
        assert(frames.size() == 2);
        assert(frames[0].pts_90k == 0);
        assert(frames[1].pts_90k == 90000);
    }

    // 2. Two AUs in one PES followed by another PES must NOT steal PES #2's PTS
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, 9000, std::nullopt, {
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02
        }));
        AppendBytes(s, BuildPes(0xE0, 16200, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x03}));
        demuxer.Feed(s.data(), s.size());
        demuxer.Flush();
        assert(frames.size() == 3);
        assert(frames[0].pts_90k == 9000);
        assert(frames[1].pts_90k == 12600); // 9000 + 3600 fallback, not stolen 16200
        assert(frames[2].pts_90k == 16200);
    }

    // 2c. Untimestamped AU after a B-frame stream P-frame (PTS > DTS) must not carry forward stale CTS
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, 23400, 9000, {
            0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x01, 0x9E, 0x02
        }));
        demuxer.Feed(s.data(), s.size());
        demuxer.Flush();
        assert(frames.size() == 2);
        assert(frames[0].pts_90k == 23400 && frames[0].dts_90k == 9000);
        assert(frames[1].dts_90k == 12600 && frames[1].pts_90k == 12600);
    }

    // 2b. Untimestamped SPS/PPS PES + timestamped IDR PES in same AU maps IDR's PTS to the AU
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, std::nullopt, std::nullopt, {
            0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
            0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80
        }));
        AppendBytes(s, BuildPes(0xE0, 54000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x77}));
        demuxer.Feed(s.data(), s.size());
        demuxer.Flush();
        assert(frames.size() == 1);
        assert(frames[0].pts_90k == 54000);
    }

    // 3. Back-to-back start codes (00 00 00 01 00 00 01 65 88) must NOT drop IDR
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        const auto pes = BuildPes(0xE0, 9000, std::nullopt, {
            0x00, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x01, 0x65, 0x88, 0xAA,
            0x00, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x01, 0x41, 0x9A, 0xBB
        });
        demuxer.Feed(pes.data(), pes.size());
        demuxer.Flush();
        assert(frames.size() == 2);
        assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x01, 0x65, 0x88, 0xAA, 0x00, 0x00, 0x00, 0x01}));
        assert((frames[1].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x01, 0x41, 0x9A, 0xBB}));
    }

    // 4. Dual video stream IDs (0xE0 + 0xE1): lock onto first accepted video track, ignore secondary
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11}));
        AppendBytes(s, BuildPes(0xE1, 99999, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x99}));
        AppendBytes(s, BuildPes(0xE0, 12600, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22}));
        demuxer.Feed(s.data(), s.size());
        demuxer.Flush();
        assert(frames.size() == 2);
        assert(demuxer.stats().ignored_non_h264_pes == 1);
        assert(frames[0].pts_90k == 9000);
        assert(frames[1].pts_90k == 12600);
    }

    // 5. Reset() called inside on_video_frame_ stops delivering queued pre-reset frames
    {
        int delivered = 0;
        PsDemuxer* ptr = nullptr;
        PsDemuxer demuxer([&](const PsVideoFrame&) {
            delivered++;
            ptr->Reset();
        });
        ptr = &demuxer;
        std::vector<uint8_t> s;
        AppendBytes(s, BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01}));
        AppendBytes(s, BuildPes(0xE0, 12600, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02}));
        AppendBytes(s, BuildPes(0xE0, 16200, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x03}));
        demuxer.Feed(s.data(), s.size());
        assert(delivered == 1);
        assert(demuxer.stats().assembled_frames == 0);
    }
}

// Memory cap: exceeding 16MB in buffer_ or combined ES+metadata drops undelimited data, counts stats, and resyncs
void TestBufferAndEsOverflow16MbResync() {
    std::vector<PsVideoFrame> frames;
    PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

    // Case 1: buffer_ overflow via unbounded PES_packet_length == 0 (> 16MB with no next PS start code)
    const std::vector<uint8_t> open_pes_hdr = {
        0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x80, 0x05,
        0x21, 0x00, 0x01, 0x00, 0x01
    };
    demuxer.Feed(open_pes_hdr.data(), open_pes_hdr.size());
    const std::vector<uint8_t> filler(1024 * 1024, 0xAA);
    for (int i = 0; i < 17; ++i) {
        demuxer.Feed(filler.data(), filler.size());
    }
    assert(demuxer.stats().buffer_overflows >= 1);
    const uint64_t after_buf_overflow = demuxer.stats().buffer_overflows;
    assert(frames.empty());

    std::vector<uint8_t> recover1;
    AppendBytes(recover1, SpecC1PackHeader());
    AppendBytes(recover1, BuildPes(0xE0, 90000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11}));
    demuxer.Feed(recover1.data(), recover1.size());
    demuxer.Flush();

    assert(frames.size() == 1);
    assert(frames[0].pts_90k == 90000);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x11}));

    // Case 2: es_buf_ overflow via bounded Video PES packets accumulating > 16MB without a second AU
    frames.clear();
    const auto first_chunk = BuildPes(0xE0, 93600, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88});
    demuxer.Feed(first_chunk.data(), first_chunk.size());
    const std::vector<uint8_t> es_filler(32 * 1024, 0xBB);
    const auto cont_pes = BuildPes(0xE0, std::nullopt, std::nullopt, es_filler);
    for (int i = 0; i < 520; ++i) {
        demuxer.Feed(cont_pes.data(), cont_pes.size());
    }
    assert(demuxer.stats().buffer_overflows > after_buf_overflow);
    const uint64_t after_es_overflow = demuxer.stats().buffer_overflows;
    assert(frames.empty());

    const auto recover2 = BuildPes(0xE0, 180000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x22});
    demuxer.Feed(recover2.data(), recover2.size());
    demuxer.Flush();

    assert(frames.size() == 1);
    assert(frames[0].pts_90k == 180000);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x22}));

    // Case 3: O(N) DoS & metadata cap guard: 4-byte Filler NALUs (00 00 01 0C) trip combined 16MB cap fast,
    // and empty-payload PES packets do not accumulate in pts_queue_
    frames.clear();
    const auto empty_pes = BuildPes(0xE0, 183600, std::nullopt, {});
    for (int i = 0; i < 5000; ++i) {
        demuxer.Feed(empty_pes.data(), empty_pes.size());
    }
    assert(demuxer.stats().buffer_overflows == after_es_overflow);

    std::vector<uint8_t> filler_nalus;
    filler_nalus.reserve(16 * 1024);
    for (int i = 0; i < 4096; ++i) {
        filler_nalus.push_back(0x00);
        filler_nalus.push_back(0x00);
        filler_nalus.push_back(0x01);
        filler_nalus.push_back(0x0C);
    }
    const auto filler_pes = BuildPes(0xE0, std::nullopt, std::nullopt, filler_nalus);
    // ~200 * 4096 NALUs => metadata trips 16MB combined cap well before es_buf_ hits 16MB
    for (int i = 0; i < 200 && demuxer.stats().buffer_overflows == after_es_overflow; ++i) {
        demuxer.Feed(filler_pes.data(), filler_pes.size());
    }
    assert(demuxer.stats().buffer_overflows > after_es_overflow);

    const auto recover3 = BuildPes(0xE0, 270000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x33});
    demuxer.Feed(recover3.data(), recover3.size());
    demuxer.Flush();
    assert(frames.size() == 1);
    assert(frames[0].pts_90k == 270000);
    assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x33}));
}

} // namespace

int main() {
    TestSpecC1PackSystemAndPsm();
    TestSpecC2VideoPesPtsAndIgnoreAudioAndH265();
    TestSpecC3CrossPesStartCodeTear7ByteChunks();
    TestExtra1ZeroLengthVideoPes();
    TestExtra2MultiSliceAndPrefixBoundaries();
    TestExtra3Pts33BitWrapAround();
    TestExtra4GarbageResyncAndReset();
    TestReviewRegressions();
    TestBufferAndEsOverflow16MbResync();
    std::printf("test_ps_demuxer: ALL PASSED\n");
    return 0;
}
