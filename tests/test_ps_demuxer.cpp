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

    // PSM mapping 0xE0 -> unsupported MPEG-2 video (0x02): must ignore video PES safely
    std::vector<PsVideoFrame> mpeg2_frames;
    PsDemuxer mpeg2_demuxer([&](const PsVideoFrame& f) { mpeg2_frames.push_back(f); });
    const std::vector<uint8_t> mpeg2_psm = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04,
        0x02, 0xE0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const auto mpeg2_pes = BuildPes(0xE0, 90000, std::nullopt, {0x00, 0x00, 0x01, 0xB3, 0x11, 0x22});
    mpeg2_demuxer.Feed(mpeg2_psm.data(), mpeg2_psm.size());
    mpeg2_demuxer.Feed(mpeg2_pes.data(), mpeg2_pes.size());
    mpeg2_demuxer.Flush();

    assert(mpeg2_demuxer.stream_map().at(0xE0) == PsCodecType::Unknown);
    assert(mpeg2_demuxer.stats().video_pes_packets == 0);
    assert(mpeg2_demuxer.stats().ignored_non_h264_pes == 1);
    assert(mpeg2_frames.empty());

    // PSM mapping 0xE0 -> H.265 (0x24): v3 accepts and tags codec=H265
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
    assert(h265_demuxer.stats().video_pes_packets == 1);
    assert(h265_demuxer.stats().ignored_non_h264_pes == 0);
    assert(h265_frames.size() == 1);
    assert(h265_frames[0].codec == PsCodecType::H265);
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

// Ticket 12 Cycle 1: PSM pure parser + stream_type mapping (5 fixed samples)
void TestV3Cycle1PsmCodecMapping() {
    // Sample 1: H.265 (0x24 -> 0xE0) + G.711A (0x90 -> 0xC0) with non-zero ps_info_len & es_info_len
    const std::vector<uint8_t> psm_h265_pcma = {
        0x00, 0x00, 0x01, 0xBC,
        0x00, 0x1B,             // packet_length = 27 (total = 33B)
        0xE1, 0xFF,             // current_next=1, version=1, marker
        0x00, 0x04,             // program_stream_info_length = 4
        0x40, 0x02, 0xAA, 0xBB, // 4B program descriptor
        0x00, 0x0D,             // elementary_stream_map_length = 13 (7 + 6)
        0x24, 0xE0, 0x00, 0x03, 0x11, 0x22, 0x33, // H.265 on 0xE0 with 3B descriptor
        0x90, 0xC0, 0x00, 0x02, 0x44, 0x55,       // G.711A on 0xC0 with 2B descriptor
        0x00, 0x00, 0x00, 0x00                    // CRC32 placeholder
    };
    assert(psm_h265_pcma.size() == 33);
    std::unordered_map<uint8_t, PsCodecType> map1;
    assert(ParsePsProgramStreamMap(psm_h265_pcma.data(), psm_h265_pcma.size(), map1));
    assert(map1.size() == 2);
    assert(map1.at(0xE0) == PsCodecType::H265);
    assert(map1.at(0xC0) == PsCodecType::G711A);

    {
        PsDemuxer demuxer([](const PsVideoFrame&) {});
        assert(demuxer.detected_video_codec() == PsCodecType::Unknown);
        assert(demuxer.detected_audio_codec() == PsCodecType::Unknown);
        demuxer.Feed(psm_h265_pcma.data(), psm_h265_pcma.size());
        assert(demuxer.detected_video_codec() == PsCodecType::H265);
        assert(demuxer.detected_audio_codec() == PsCodecType::G711A);
    }

    // Sample 2: H.264 (0x1B -> 0xE0) + G.711U (0x91 -> 0xC0)
    const std::vector<uint8_t> psm_h264_pcmu = {
        0x00, 0x00, 0x01, 0xBC,
        0x00, 0x12,             // packet_length = 18 (total = 24B)
        0xE1, 0xFF,
        0x00, 0x00,             // ps_info_len = 0
        0x00, 0x08,             // es_map_len = 8
        0x1B, 0xE0, 0x00, 0x00, // H.264 on 0xE0
        0x91, 0xC0, 0x00, 0x00, // G.711U on 0xC0
        0x00, 0x00, 0x00, 0x00
    };
    assert(psm_h264_pcmu.size() == 24);
    std::unordered_map<uint8_t, PsCodecType> map2;
    assert(ParsePsProgramStreamMap(psm_h264_pcmu.data(), psm_h264_pcmu.size(), map2));
    assert(map2.at(0xE0) == PsCodecType::H264);
    assert(map2.at(0xC0) == PsCodecType::G711U);

    {
        PsDemuxer demuxer([](const PsVideoFrame&) {});
        demuxer.Feed(psm_h264_pcmu.data(), psm_h264_pcmu.size());
        assert(demuxer.detected_video_codec() == PsCodecType::H264);
        assert(demuxer.detected_audio_codec() == PsCodecType::G711U);
    }

    // Sample 3: Unknown stream_type mapping (0x0F AAC, 0x81 AC3, 0x00, 0xFF)
    assert(MapPsStreamType(0x1B) == PsCodecType::H264);
    assert(MapPsStreamType(0x24) == PsCodecType::H265);
    assert(MapPsStreamType(0x90) == PsCodecType::G711A);
    assert(MapPsStreamType(0x91) == PsCodecType::G711U);
    assert(MapPsStreamType(0x0F) == PsCodecType::Unknown);
    assert(MapPsStreamType(0x81) == PsCodecType::Unknown);
    assert(MapPsStreamType(0x00) == PsCodecType::Unknown);
    assert(MapPsStreamType(0xFF) == PsCodecType::Unknown);

    const std::vector<uint8_t> psm_unknown_audio = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x1B, 0xE0, 0x00, 0x00,
        0x0F, 0xC0, 0x00, 0x00, // AAC -> Unknown
        0x00, 0x00, 0x00, 0x00
    };
    {
        PsDemuxer demuxer([](const PsVideoFrame&) {});
        demuxer.Feed(psm_unknown_audio.data(), psm_unknown_audio.size());
        assert(demuxer.stream_map().at(0xC0) == PsCodecType::Unknown);
        assert(demuxer.detected_video_codec() == PsCodecType::H264);
        assert(demuxer.detected_audio_codec() == PsCodecType::Unknown);
    }

    // Sample 4: Malformed / truncated PSMs return false and leave out_map intact (0 OOB under ASan)
    std::unordered_map<uint8_t, PsCodecType> guarded{{0xE0, PsCodecType::H264}};
    assert(!ParsePsProgramStreamMap(nullptr, 24, guarded));
    assert(!ParsePsProgramStreamMap(psm_h264_pcmu.data(), 11, guarded));
    // Bad start code
    std::vector<uint8_t> bad_sc = psm_h264_pcmu;
    bad_sc[3] = 0xBB;
    assert(!ParsePsProgramStreamMap(bad_sc.data(), bad_sc.size(), guarded));
    // ps_info_len overflow
    const std::vector<uint8_t> bad_ps_info = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x08, 0xE1, 0xFF,
        0x00, 0xFF, 0x00, 0x00, 0x00, 0x00
    };
    assert(!ParsePsProgramStreamMap(bad_ps_info.data(), bad_ps_info.size(), guarded));
    // es_map_len overflow
    const std::vector<uint8_t> bad_es_map = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0A, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x40, 0x24, 0xE0, 0x00, 0x00
    };
    assert(!ParsePsProgramStreamMap(bad_es_map.data(), bad_es_map.size(), guarded));
    // es_info_len overflow inside es_map
    const std::vector<uint8_t> bad_es_info = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04, 0x24, 0xE0, 0x00, 0x05,
        0x00, 0x00, 0x00, 0x00
    };
    assert(!ParsePsProgramStreamMap(bad_es_info.data(), bad_es_info.size(), guarded));
    // <16B CRC-less PSM must be rejected
    const std::vector<uint8_t> no_crc_psm = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x06, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x00
    };
    assert(!ParsePsProgramStreamMap(no_crc_psm.data(), no_crc_psm.size(), guarded));
    // es_map_len invading 4B CRC32 must be rejected so CRC bytes cannot hijack stream_map_
    const std::vector<uint8_t> crc_invade_psm = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x0C,
        0x1B, 0xE0, 0x00, 0x00,
        0x90, 0xC0, 0x00, 0x00,
        0x24, 0xE0, 0x00, 0x00
    };
    assert(!ParsePsProgramStreamMap(crc_invade_psm.data(), crc_invade_psm.size(), guarded));
    // packet_len mismatch vs total_len must be rejected
    assert(!ParsePsProgramStreamMap(psm_h264_pcmu.data(), psm_h264_pcmu.size() - 2, guarded));
    assert(guarded.size() == 1 && guarded.at(0xE0) == PsCodecType::H264);

    // Valid PSM #2 removing audio track replaces map cleanly without retaining stale 0xC0
    {
        PsDemuxer demuxer([](const PsVideoFrame&) {});
        demuxer.Feed(psm_h265_pcma.data(), psm_h265_pcma.size());
        assert(demuxer.detected_audio_codec() == PsCodecType::G711A);
        const std::vector<uint8_t> video_only_psm = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x04,
            0x24, 0xE0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        demuxer.Feed(video_only_psm.data(), video_only_psm.size());
        assert(demuxer.detected_video_codec() == PsCodecType::H265);
        assert(demuxer.detected_audio_codec() == PsCodecType::Unknown);
        assert(demuxer.stream_map().count(0xC0) == 0);
    }

    // Sample 5: No-PSM stream with video PES (0xE0) + audio PES (0xC0) -> H.264 video fallback, audio Unknown
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        const auto vpes = BuildPes(0xE0, 9000, std::nullopt, {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01});
        const auto apes = BuildPes(0xC0, 9000, std::nullopt, std::vector<uint8_t>(160, 0x55));
        demuxer.Feed(vpes.data(), vpes.size());
        demuxer.Feed(apes.data(), apes.size());
        demuxer.Flush();
        assert(demuxer.stream_map().empty());
        assert(demuxer.detected_video_codec() == PsCodecType::H264);
        assert(demuxer.detected_audio_codec() == PsCodecType::Unknown);
        assert(frames.size() == 1);
    }
}

// Ticket 12 Cycle 3: Streaming H.265 PS demux (multi-slice, TRAIL_N=0, B-frame PTS/DTS,
// cross-PES tear, PES_packet_length=0, 33-bit wrap, and 16MB overflow resync)
void TestV3Cycle3H265StreamingDemux() {
    const std::vector<uint8_t> psm_h265_pcma = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x24, 0xE0, 0x00, 0x00, // H.265
        0x90, 0xC0, 0x00, 0x00, // G.711A
        0x00, 0x00, 0x00, 0x00
    };

    // AU0: VPS + SPS + PPS + multi-slice IDR_W_RADL (first_slice=1 then first_slice=0)
    const std::vector<uint8_t> au0 = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x60, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x40,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0x11,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x00, 0x22 // continuation slice -> MUST stay in AU0
    };
    // AU1: TRAIL_N (nal_type == 0, temporal_id_plus1=1, first_slice=1) with B-frame PTS > DTS
    const std::vector<uint8_t> au1 = {
        0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0x33, 0x44
    };
    // AU2: CRA_NUT (type=21) preceded by AUD(35)
    const std::vector<uint8_t> au2 = {
        0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50,
        0x00, 0x00, 0x00, 0x01, 0x2A, 0x01, 0x80, 0x55
    };

    // Part A: Chunked feed (5B chunks) + PES_packet_length=0 + B-frame PTS/DTS + multi-slice + TRAIL_N
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

        std::vector<uint8_t> stream;
        AppendBytes(stream, SpecC1PackHeader());
        AppendBytes(stream, psm_h265_pcma);
        AppendBytes(stream, BuildPes(0xE0, 9000, 9000, au0, /*zero_length=*/true));
        AppendBytes(stream, SpecC1PackHeader());
        AppendBytes(stream, BuildPes(0xE0, 19800, 12600, au1));
        AppendBytes(stream, BuildPes(0xE0, 16200, 16200, au2));

        FeedInChunks(demuxer, stream, 5);
        demuxer.Flush();

        assert(demuxer.detected_video_codec() == PsCodecType::H265);
        assert(demuxer.detected_audio_codec() == PsCodecType::G711A);
        assert(frames.size() == 3);
        assert(frames[0].codec == PsCodecType::H265);
        assert(frames[0].pts_90k == 9000 && frames[0].dts_90k == 9000);
        assert(frames[0].annexb_data == au0);
        assert(frames[1].codec == PsCodecType::H265);
        assert(frames[1].pts_90k == 19800 && frames[1].dts_90k == 12600);
        assert(frames[1].annexb_data == au1);
        assert(frames[2].codec == PsCodecType::H265);
        assert(frames[2].pts_90k == 16200 && frames[2].dts_90k == 16200);
        assert(frames[2].annexb_data == au2);
    }

    // Part B: Split right across 2B H.265 NAL header (00 | 01 80 BB) + non-3600 33-bit PTS wrap
    // (kWrap - 1800 -> 5400, delta 7200 != 3600 fallback, proving UnwrapTimestamp33 & au_match_limit work)
    {
        constexpr int64_t kWrap = int64_t{1} << 33;
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });

        demuxer.Feed(psm_h265_pcma.data(), psm_h265_pcma.size());
        const auto p1 = BuildPes(0xE0, kWrap - 1800, std::nullopt,
                                 {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0xAA,
                                  0x00, 0x00, 0x00, 0x01, 0x00});
        const auto p2 = BuildPes(0xE0, 5400, std::nullopt, {0x01, 0x80, 0xBB});
        demuxer.Feed(p1.data(), p1.size());
        assert(frames.empty()); // Waiting for 2nd NAL header byte + 3rd byte first_slice
        demuxer.Feed(p2.data(), p2.size());
        assert(frames.size() == 1);
        demuxer.Flush();
        assert(frames.size() == 2);
        assert(frames[0].pts_90k == kWrap - 1800);
        assert(frames[1].pts_90k == kWrap + 5400);
        assert(frames[1].pts_90k > frames[0].pts_90k);
        assert((frames[1].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0xBB}));
    }

    // Part C: Back-to-back start codes actually emit a valid H.265 frame, AND single-PES coalesced multi-AU
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        demuxer.Feed(psm_h265_pcma.data(), psm_h265_pcma.size());

        // Single PES carrying back-to-back start code + 2 complete H.265 AUs (coalesced PES)
        const auto coalesced = BuildPes(0xE0, 9000, std::nullopt, {
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0xEE,
            0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0xDD
        });
        demuxer.Feed(coalesced.data(), coalesced.size());
        assert(frames.size() == 1);
        demuxer.Flush();
        assert(frames.size() == 2);
        assert(frames[0].codec == PsCodecType::H265 && frames[0].pts_90k == 9000);
        assert((frames[0].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0xEE}));
        assert(frames[1].codec == PsCodecType::H265 && frames[1].pts_90k == 12600);
        assert((frames[1].annexb_data == std::vector<uint8_t>{0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0xDD}));
    }

    // Part D: 16MB ES overflow resyncs cleanly to subsequent H.265 frame
    {
        std::vector<PsVideoFrame> frames;
        PsDemuxer demuxer([&](const PsVideoFrame& f) { frames.push_back(f); });
        demuxer.Feed(psm_h265_pcma.data(), psm_h265_pcma.size());

        const auto open_au = BuildPes(0xE0, 9000, std::nullopt, {
            0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0xEE
        });
        demuxer.Feed(open_au.data(), open_au.size());
        const std::vector<uint8_t> filler(32 * 1024, 0x55);
        const auto cont = BuildPes(0xE0, std::nullopt, std::nullopt, filler);
        for (int i = 0; i < 520; ++i) {
            demuxer.Feed(cont.data(), cont.size());
        }
        assert(demuxer.stats().buffer_overflows >= 1);
        assert(frames.empty());

        const auto rec = BuildPes(0xE0, 90000, std::nullopt,
                                  {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0x99});
        demuxer.Feed(rec.data(), rec.size());
        demuxer.Flush();
        assert(frames.size() == 1);
        assert(frames[0].codec == PsCodecType::H265);
        assert(frames[0].pts_90k == 90000);
    }
}

// Ticket 14 Cycle 1: G.711A/U audio PES demuxing (480B coalescing, 100+220B split, 33-bit PTS wrap,
// no-PSM ignore, Reset/re-entrancy safety)
void TestV3Ticket14Cycle1G711AudioPes() {
    // 1. PCMA (0x90) coalesced single PES: 480B -> 3 x 160B, PTS 90000 / 91800 / 93600
    {
        const std::vector<uint8_t> psm_h264_pcma = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x08,
            0x1B, 0xE0, 0x00, 0x00,
            0x90, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<uint8_t> raw480(480);
        for (size_t i = 0; i < raw480.size(); ++i) {
            raw480[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xFFu);
        }

        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([](const PsVideoFrame&) {},
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });

        std::vector<uint8_t> stream;
        AppendBytes(stream, SpecC1PackHeader());
        AppendBytes(stream, psm_h264_pcma);
        AppendBytes(stream, BuildPes(0xC0, 90000, std::nullopt, raw480));
        FeedInChunks(demuxer, stream, 19);
        demuxer.Flush();

        assert(demuxer.stats().audio_pes_packets == 1);
        assert(demuxer.stats().audio_frames == 3);
        assert(aframes.size() == 3);
        for (size_t k = 0; k < 3; ++k) {
            assert(aframes[k].codec == PsCodecType::G711A);
            assert(aframes[k].payload.size() == 160);
            assert(aframes[k].pts_90k == 90000 + static_cast<int64_t>(k) * 1800);
            assert(aframes[k].pts_ms == 1000 + static_cast<int64_t>(k) * 20);
            assert(std::equal(aframes[k].payload.begin(), aframes[k].payload.end(),
                              raw480.begin() + static_cast<std::ptrdiff_t>(k * 160)));
        }
    }

    // 2. PCMU (0x91) split across PES: 100B + 220B -> 2 x 160B (plus 50B trailing <160B NOT emitted on Flush)
    {
        const std::vector<uint8_t> psm_h265_pcmu = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x08,
            0x24, 0xE0, 0x00, 0x00,
            0x91, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<uint8_t> raw320(320);
        for (size_t i = 0; i < raw320.size(); ++i) {
            raw320[i] = static_cast<uint8_t>((i * 13u + 0x20u) & 0xFFu);
        }
        std::vector<uint8_t> part1(raw320.begin(), raw320.begin() + 100);
        std::vector<uint8_t> part2(raw320.begin() + 100, raw320.end());
        std::vector<uint8_t> tail50(50, 0x7Fu);

        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([](const PsVideoFrame&) {},
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });

        demuxer.Feed(psm_h265_pcmu.data(), psm_h265_pcmu.size());
        const auto pes1 = BuildPes(0xC0, 180000, std::nullopt, part1);
        const auto pes2 = BuildPes(0xC0, 181125, std::nullopt, part2);
        const auto pes3 = BuildPes(0xC0, 183600, std::nullopt, tail50);
        demuxer.Feed(pes1.data(), pes1.size());
        assert(aframes.empty());
        demuxer.Feed(pes2.data(), pes2.size());
        assert(aframes.size() == 2);
        demuxer.Feed(pes3.data(), pes3.size());
        demuxer.Flush();
        assert(aframes.size() == 2); // Incomplete 50B tail not emitted

        assert(aframes[0].codec == PsCodecType::G711U);
        assert(aframes[0].pts_90k == 180000);
        assert(aframes[0].pts_ms == 2000);
        assert(std::equal(aframes[0].payload.begin(), aframes[0].payload.end(), raw320.begin()));

        assert(aframes[1].codec == PsCodecType::G711U);
        assert(aframes[1].pts_90k == 181800);
        assert(aframes[1].pts_ms == 2020);
        assert(std::equal(aframes[1].payload.begin(), aframes[1].payload.end(), raw320.begin() + 160));
    }

    // 3. 33-bit PTS wrap-around across 2^33 stays strictly monotonic (+1800)
    {
        constexpr int64_t kWrap = int64_t{1} << 33;
        const std::vector<uint8_t> psm_pcma = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x04,
            0x90, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([](const PsVideoFrame&) {},
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });

        demuxer.Feed(psm_pcma.data(), psm_pcma.size());
        const auto p1 = BuildPes(0xC0, kWrap - 900, std::nullopt, std::vector<uint8_t>(160, 0xAA));
        const auto p2 = BuildPes(0xC0, 900, std::nullopt, std::vector<uint8_t>(160, 0xBB));
        const auto p3 = BuildPes(0xC0, 2700, std::nullopt, std::vector<uint8_t>(160, 0xCC));
        demuxer.Feed(p1.data(), p1.size());
        demuxer.Feed(p2.data(), p2.size());
        demuxer.Feed(p3.data(), p3.size());
        assert(aframes.size() == 3);
        assert(aframes[0].pts_90k == kWrap - 900);
        assert(aframes[1].pts_90k == kWrap + 900);
        assert(aframes[2].pts_90k == kWrap + 2700);
        assert(aframes[1].pts_90k - aframes[0].pts_90k == 1800);
        assert(aframes[2].pts_90k - aframes[1].pts_90k == 1800);
    }

    // 4. Without PSM (or non-G.711 audio in PSM), audio PES is ignored while H.264 video still decodes
    {
        std::vector<PsVideoFrame> vframes;
        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([&](const PsVideoFrame& vf) { vframes.push_back(vf); },
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });
        const auto vpes = BuildPes(0xE0, 9000, std::nullopt,
                                   {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01});
        const auto apes = BuildPes(0xC0, 9000, std::nullopt, std::vector<uint8_t>(320, 0x55));
        demuxer.Feed(vpes.data(), vpes.size());
        demuxer.Feed(apes.data(), apes.size());
        demuxer.Flush();
        assert(vframes.size() == 1);
        assert(vframes[0].codec == PsCodecType::H264);
        assert(aframes.empty());
        assert(demuxer.stats().audio_frames == 0);
        assert(demuxer.stats().audio_pes_packets == 1);
    }

    // 5. Reset() inside on_audio_frame_ stops remaining queued audio frames cleanly (ASan safe)
    {
        const std::vector<uint8_t> psm_pcma = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x04,
            0x90, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        int delivered = 0;
        PsDemuxer* ptr = nullptr;
        PsDemuxer demuxer([](const PsVideoFrame&) {},
                          [&](const PsAudioFrame&) {
                              delivered++;
                              ptr->Reset();
                          });
        ptr = &demuxer;
        std::vector<uint8_t> s = psm_pcma;
        AppendBytes(s, BuildPes(0xC0, 90000, std::nullopt, std::vector<uint8_t>(480, 0xD5)));
        demuxer.Feed(s.data(), s.size());
        assert(delivered == 1);
        assert(demuxer.stats().audio_frames == 0);
    }

    // 6. Blocker #1 regression: stale <160B half-packet discarded & re-anchored after silence/loss PTS jump
    {
        const std::vector<uint8_t> psm_pcma = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x04,
            0x90, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([](const PsVideoFrame&) {},
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });
        demuxer.Feed(psm_pcma.data(), psm_pcma.size());

        // 80B partial frame at pts=90000, then 2s silence gap -> new 160B talkspurt at pts=270000
        const auto stale_half = BuildPes(0xC0, 90000, std::nullopt, std::vector<uint8_t>(80, 0x11));
        const auto fresh1 = BuildPes(0xC0, 270000, std::nullopt, std::vector<uint8_t>(160, 0x55));
        const auto fresh2 = BuildPes(0xC0, 271800, std::nullopt, std::vector<uint8_t>(160, 0x66));
        demuxer.Feed(stale_half.data(), stale_half.size());
        assert(aframes.empty());
        demuxer.Feed(fresh1.data(), fresh1.size());
        demuxer.Feed(fresh2.data(), fresh2.size());
        assert(aframes.size() == 2);
        assert(aframes[0].pts_90k == 270000);
        assert(aframes[0].payload == std::vector<uint8_t>(160, 0x55));
        assert(aframes[1].pts_90k == 271800);
        assert(aframes[1].payload == std::vector<uint8_t>(160, 0x66));
    }

    // 7. Blocker #2 regression: audio starting after video wraps across 2^33 aligns to video's epoch (0 skew)
    {
        constexpr int64_t kWrap = int64_t{1} << 33;
        const std::vector<uint8_t> psm_av = {
            0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
            0x00, 0x00, 0x00, 0x08,
            0x1B, 0xE0, 0x00, 0x00,
            0x90, 0xC0, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<PsVideoFrame> vframes;
        std::vector<PsAudioFrame> aframes;
        PsDemuxer demuxer([&](const PsVideoFrame& vf) { vframes.push_back(vf); },
                          [&](const PsAudioFrame& af) { aframes.push_back(af); });
        demuxer.Feed(psm_av.data(), psm_av.size());

        // Video wraps across 2^33 BEFORE the very first audio PES arrives at raw pts=1800
        const auto v0 = BuildPes(0xE0, kWrap - 1800, kWrap - 1800,
                                 {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x01});
        const auto v1 = BuildPes(0xE0, 1800, 1800,
                                 {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x02});
        const auto a1 = BuildPes(0xC0, 1800, std::nullopt, std::vector<uint8_t>(160, 0xD5));
        demuxer.Feed(v0.data(), v0.size());
        demuxer.Feed(v1.data(), v1.size());
        demuxer.Feed(a1.data(), a1.size());
        demuxer.Flush();

        assert(vframes.size() == 2);
        assert(aframes.size() == 1);
        assert(vframes[1].pts_90k == kWrap + 1800);
        assert(aframes[0].pts_90k == kWrap + 1800);
    }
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
    TestV3Cycle1PsmCodecMapping();
    TestV3Cycle3H265StreamingDemux();
    TestV3Ticket14Cycle1G711AudioPes();
    std::printf("test_ps_demuxer: ALL PASSED\n");
    return 0;
}
