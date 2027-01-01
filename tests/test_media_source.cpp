#include "media/media_source.h"

#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n";    \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

#define EXPECT_EQ(actual, expected)                                                         \
    do {                                                                                    \
        auto _a = (actual);                                                                 \
        auto _e = (expected);                                                               \
        if (!(_a == _e)) {                                                                  \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #actual           \
                      << " != " #expected << " (got='" << _a << "', expected='" << _e       \
                      << "')\n";                                                            \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

struct FakeSink : public gb28181::MediaSink {
    std::vector<std::string> events;
    std::vector<std::vector<uint8_t>> sps_history;
    std::vector<std::vector<uint8_t>> pps_history;
    std::vector<gb28181::MediaFramePtr> frames;
    int ready_count{0};
    int last_error_status{0};
    std::string last_error_reason;
    int error_count{0};

    std::function<void()> on_ready_hook;
    std::function<void()> on_seq_hook;
    std::function<void(const gb28181::MediaFramePtr&)> on_frame_hook;
    std::function<void(int)> on_error_hook;

    void OnStreamReady() override {
        ++ready_count;
        events.push_back("ready");
        if (on_ready_hook) {
            on_ready_hook();
        }
    }

    void OnSequenceHeader(const std::vector<uint8_t>& sps,
                          const std::vector<uint8_t>& pps) override {
        sps_history.push_back(sps);
        pps_history.push_back(pps);
        events.push_back("seq");
        if (on_seq_hook) {
            on_seq_hook();
        }
    }

    void OnVideoFrame(const gb28181::MediaFramePtr& frame) override {
        frames.push_back(frame);
        events.push_back(frame->is_keyframe ? "idr" : "p");
        if (on_frame_hook) {
            on_frame_hook(frame);
        }
    }

    void OnStreamError(int http_status, const char* reason) override {
        ++error_count;
        last_error_status = http_status;
        last_error_reason = reason ? reason : "";
        events.push_back("err:" + std::to_string(http_status));
        if (on_error_hook) {
            on_error_hook(http_status);
        }
    }
};

void AppendStartCode4(std::vector<uint8_t>& buf) {
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
}

std::vector<uint8_t> MakeNaluPayload(uint8_t nal_header, size_t total_len, uint8_t fill) {
    std::vector<uint8_t> out(total_len, fill);
    out[0] = nal_header;
    return out;
}

std::vector<uint8_t> MakeAnnexB(const std::vector<std::vector<uint8_t>>& nalus) {
    std::vector<uint8_t> au;
    for (const auto& n : nalus) {
        AppendStartCode4(au);
        au.insert(au.end(), n.begin(), n.end());
    }
    return au;
}

// 1. Edge Case 3a + Ticket 04 Mid-stream 1-GOP zero-copy instant playback
void TestPreIdrDropColdStartAndMidStreamReplay() {
    gb28181::MediaSource src;
    FakeSink sink1;
    src.AddSink(&sink1);
    EXPECT_EQ(src.sink_count(), static_cast<size_t>(1));
    EXPECT_TRUE(!src.is_ready());

    const std::vector<uint8_t> sps1 = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps1 = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr1 = {0x65, 0x88, 0x84, 0x01};
    const std::vector<uint8_t> p1 = {0x41, 0x9A, 0x01, 0x02};
    const std::vector<uint8_t> p2 = {0x41, 0x9A, 0x03, 0x04};

    // P-frame before SPS/PPS/IDR -> MUST be dropped, NOT forwarded, NOT cached
    const auto pre_p1 = MakeAnnexB({p1});
    src.PushAnnexBFrame(10, 10, pre_p1.data(), pre_p1.size());
    EXPECT_TRUE(!src.is_ready());
    EXPECT_EQ(src.dropped_pre_idr_frames(), 1ULL);
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(0));
    EXPECT_EQ(sink1.events.size(), static_cast<size_t>(0));

    // SPS/PPS only (no IDR yet) followed by P-frame -> still NOT ready, P-frame still dropped
    const auto sps_pps_only = MakeAnnexB({sps1, pps1});
    src.PushAnnexBFrame(20, 20, sps_pps_only.data(), sps_pps_only.size());
    EXPECT_TRUE(!src.is_ready());
    src.PushAnnexBFrame(30, 30, pre_p1.data(), pre_p1.size());
    EXPECT_TRUE(!src.is_ready());
    EXPECT_EQ(src.dropped_pre_idr_frames(), 2ULL);
    EXPECT_EQ(sink1.events.size(), static_cast<size_t>(0));

    // First IDR arrives -> triggers ready -> seq -> idr on pending sink1
    const auto au_idr1 = MakeAnnexB({idr1});
    src.PushAnnexBFrame(40, 40, au_idr1.data(), au_idr1.size());
    EXPECT_TRUE(src.is_ready());
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(1));
    EXPECT_EQ(sink1.events.size(), static_cast<size_t>(3));
    if (sink1.events.size() == 3) {
        EXPECT_EQ(sink1.events[0], std::string("ready"));
        EXPECT_EQ(sink1.events[1], std::string("seq"));
        EXPECT_EQ(sink1.events[2], std::string("idr"));
    }
    EXPECT_EQ(sink1.frames.size(), static_cast<size_t>(1));
    // Verify AVCC 4-byte length prefix: 00 00 00 04 65 88 84 01
    if (!sink1.frames.empty()) {
        const auto& payload = sink1.frames[0]->avcc_payload;
        EXPECT_EQ(payload.size(), static_cast<size_t>(8));
        if (payload.size() == 8) {
            EXPECT_EQ(payload[0], static_cast<uint8_t>(0x00));
            EXPECT_EQ(payload[3], static_cast<uint8_t>(0x04));
            EXPECT_EQ(payload[4], static_cast<uint8_t>(0x65));
        }
    }

    // Push two P-frames
    const auto au_p1 = MakeAnnexB({p1});
    const auto au_p2 = MakeAnnexB({p2});
    src.PushAnnexBFrame(80, 80, au_p1.data(), au_p1.size());
    src.PushAnnexBFrame(120, 120, au_p2.data(), au_p2.size());
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(3));
    EXPECT_EQ(sink1.frames.size(), static_cast<size_t>(3));

    // Mid-stream 2nd sink joins -> IMMEDIATELY gets ready + SPS/PPS + entire 1 GOP (zero-copy pointers!)
    FakeSink sink2;
    src.AddSink(&sink2);
    EXPECT_EQ(sink2.ready_count, 1);
    EXPECT_EQ(sink2.sps_history.size(), static_cast<size_t>(1));
    if (!sink2.sps_history.empty() && !sink2.pps_history.empty()) {
        EXPECT_TRUE(sink2.sps_history[0] == sps1);
        EXPECT_TRUE(sink2.pps_history[0] == pps1);
    }
    EXPECT_EQ(sink2.frames.size(), static_cast<size_t>(3));
    if (sink2.frames.size() == 3 && sink1.frames.size() == 3) {
        EXPECT_TRUE(sink2.frames[0].get() == sink1.frames[0].get());
        EXPECT_TRUE(sink2.frames[1].get() == sink1.frames[1].get());
        EXPECT_TRUE(sink2.frames[2].get() == sink1.frames[2].get());
    }
}

// 2. Edge Case 3b: Mid-stream SPS/PPS change updates sequence header & refreshes GOP cache
void TestMidStreamSpsPpsChange() {
    gb28181::MediaSource src;
    FakeSink sink1;
    src.AddSink(&sink1);

    const std::vector<uint8_t> sps1 = {0x67, 0x42, 0xC0, 0x1E};
    const std::vector<uint8_t> pps1 = {0x68, 0xCE, 0x38, 0x80};
    const std::vector<uint8_t> idr1 = {0x65, 0x11, 0x22};
    const std::vector<uint8_t> p1 = {0x41, 0x33, 0x44};

    const auto au1 = MakeAnnexB({sps1, pps1, idr1});
    src.PushAnnexBFrame(0, 0, au1.data(), au1.size());
    const auto au_p1 = MakeAnnexB({p1});
    src.PushAnnexBFrame(40, 40, au_p1.data(), au_p1.size());
    EXPECT_EQ(sink1.sps_history.size(), static_cast<size_t>(1));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(2));

    // Same SPS/PPS repeated with next IDR -> does NOT emit redundant OnSequenceHeader, replaces GOP
    const std::vector<uint8_t> idr2 = {0x65, 0x55, 0x66};
    const auto au2 = MakeAnnexB({sps1, pps1, idr2});
    src.PushAnnexBFrame(80, 80, au2.data(), au2.size());
    EXPECT_EQ(sink1.sps_history.size(), static_cast<size_t>(1));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(1));

    // Changed SPS/PPS bundled with IDR -> updates seq header, notifies sink1 BEFORE new IDR, resets GOP
    const std::vector<uint8_t> sps2 = {0x67, 0x64, 0x00, 0x1F, 0xAA};
    const std::vector<uint8_t> pps2 = {0x68, 0xEB, 0xE3, 0xCB, 0x22};
    const std::vector<uint8_t> idr3 = {0x65, 0x77, 0x88};
    const auto au3 = MakeAnnexB({sps2, pps2, idr3});
    src.PushAnnexBFrame(120, 120, au3.data(), au3.size());

    EXPECT_EQ(sink1.sps_history.size(), static_cast<size_t>(2));
    if (sink1.sps_history.size() >= 2 && sink1.pps_history.size() >= 2) {
        EXPECT_TRUE(sink1.sps_history[1] == sps2);
        EXPECT_TRUE(sink1.pps_history[1] == pps2);
    }
    EXPECT_TRUE(src.sps() == sps2);
    EXPECT_TRUE(src.pps() == pps2);
    // Order check: last two events on sink1 are "seq" then "idr"
    EXPECT_TRUE(sink1.events.size() >= 2);
    if (sink1.events.size() >= 2) {
        EXPECT_EQ(sink1.events[sink1.events.size() - 2], std::string("seq"));
        EXPECT_EQ(sink1.events[sink1.events.size() - 1], std::string("idr"));
    }

    // Late joiner gets SPS2/PPS2 and only IDR3 (never old GOP)
    FakeSink sink_late;
    src.AddSink(&sink_late);
    EXPECT_EQ(sink_late.sps_history.size(), static_cast<size_t>(1));
    if (!sink_late.sps_history.empty() && !sink_late.pps_history.empty()) {
        EXPECT_TRUE(sink_late.sps_history[0] == sps2);
        EXPECT_TRUE(sink_late.pps_history[0] == pps2);
    }
    EXPECT_EQ(sink_late.frames.size(), static_cast<size_t>(1));
    if (!sink_late.frames.empty()) {
        EXPECT_EQ(sink_late.frames[0]->pts_ms, 120);
    }

    // Standalone SPS/PPS change (without IDR yet) clears stale GOP so new joiners wait for next IDR (no stray P)
    const std::vector<uint8_t> sps3 = {0x67, 0x64, 0x00, 0x20, 0xBB};
    const auto au_sps3_only = MakeAnnexB({sps3, pps2});
    src.PushAnnexBFrame(160, 160, au_sps3_only.data(), au_sps3_only.size());
    EXPECT_EQ(sink1.sps_history.size(), static_cast<size_t>(3));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(0));

    FakeSink sink_after_sps;
    src.AddSink(&sink_after_sps);
    EXPECT_EQ(sink_after_sps.ready_count, 1);
    EXPECT_EQ(sink_after_sps.frames.size(), static_cast<size_t>(0));
    // Push P-frame before next IDR -> live sink1 gets it, but sink_after_sps waits for IDR
    src.PushAnnexBFrame(200, 200, au_p1.data(), au_p1.size());
    EXPECT_EQ(sink_after_sps.frames.size(), static_cast<size_t>(0));
    // Push next IDR -> sink_after_sps receives IDR and resumes normal streaming
    const auto au_idr4 = MakeAnnexB({{0x65, 0x99, 0xAA}});
    src.PushAnnexBFrame(240, 240, au_idr4.data(), au_idr4.size());
    EXPECT_EQ(sink_after_sps.frames.size(), static_cast<size_t>(1));
    if (!sink_after_sps.frames.empty()) {
        EXPECT_TRUE(sink_after_sps.frames[0]->is_keyframe);
        EXPECT_EQ(sink_after_sps.frames[0]->pts_ms, 240);
    }
}

// 3. Edge Case 4: Bounded GOP cache byte limit
void TestBoundedGopCacheByteCap() {
    constexpr size_t kMaxGopBytes = 200;
    gb28181::MediaSource src(kMaxGopBytes);
    FakeSink live_sink;
    src.AddSink(&live_sink);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC};

    // GOP #1: IDR (4B len + 46B = 50B) + P1 (50B) + P2 (50B) = 150B <= 200B
    const auto g1_idr = MakeAnnexB({sps, pps, MakeNaluPayload(0x65, 46, 0xA1)});
    const auto g1_p = MakeAnnexB({MakeNaluPayload(0x41, 46, 0xB1)});
    src.PushAnnexBFrame(0, 0, g1_idr.data(), g1_idr.size());
    src.PushAnnexBFrame(40, 40, g1_p.data(), g1_p.size());
    src.PushAnnexBFrame(80, 80, g1_p.data(), g1_p.size());
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(3));
    EXPECT_EQ(src.gop_cached_bytes(), static_cast<size_t>(150));

    // GOP #2: New IDR evicts old GOP completely; P frames fill up to 200B cap then stop caching
    const auto g2_idr = MakeAnnexB({MakeNaluPayload(0x65, 56, 0xA2)}); // AVCC = 60B
    const auto g2_p = MakeAnnexB({MakeNaluPayload(0x41, 66, 0xB2)});   // AVCC = 70B each
    src.PushAnnexBFrame(120, 120, g2_idr.data(), g2_idr.size());
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(1));
    EXPECT_EQ(src.gop_cached_bytes(), static_cast<size_t>(60));

    src.PushAnnexBFrame(160, 160, g2_p.data(), g2_p.size()); // 60 + 70 = 130 <= 200 (cached)
    src.PushAnnexBFrame(200, 200, g2_p.data(), g2_p.size()); // 130 + 70 = 200 <= 200 (cached)
    src.PushAnnexBFrame(240, 240, g2_p.data(), g2_p.size()); // 200 + 70 > 200 (NOT cached, live ok)
    src.PushAnnexBFrame(280, 280, g2_p.data(), g2_p.size()); // still capped (NOT cached, live ok)

    EXPECT_TRUE(src.gop_cached_bytes() <= kMaxGopBytes);
    EXPECT_EQ(src.gop_cached_bytes(), static_cast<size_t>(200));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(3));
    EXPECT_EQ(src.gop_truncated_frames(), 2ULL);
    // Live sink received ALL 8 frames (3 in GOP1 + 5 in GOP2)
    EXPECT_EQ(live_sink.frames.size(), static_cast<size_t>(8));

    // Late joiner gets valid prefix from latest IDR2: pts 120, 160, 200
    FakeSink late;
    src.AddSink(&late);
    EXPECT_EQ(late.frames.size(), static_cast<size_t>(3));
    if (late.frames.size() == 3) {
        EXPECT_TRUE(late.frames[0]->is_keyframe);
        EXPECT_EQ(late.frames[0]->pts_ms, 120);
        EXPECT_EQ(late.frames[1]->pts_ms, 160);
        EXPECT_EQ(late.frames[2]->pts_ms, 200);
    }

    // Oversized single IDR (> 200B): evicts old GOP, keeps gop_cached_bytes == 0, still delivers live
    const auto huge_idr = MakeAnnexB({MakeNaluPayload(0x65, 250, 0xCC)}); // AVCC = 254B > 200B
    src.PushAnnexBFrame(320, 320, huge_idr.data(), huge_idr.size());
    EXPECT_EQ(src.gop_cached_bytes(), static_cast<size_t>(0));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(0));
    EXPECT_EQ(live_sink.frames.size(), static_cast<size_t>(9));
}

// 4. Addition 4: Re-entrant self-removal & cross-removal inside MediaSink callbacks
void TestReentrantSinkRemovalSafety() {
    gb28181::MediaSource src;
    FakeSink sinkA, sinkB, sinkC, sinkD;

    // Case A: Pending sinkA removes itself inside OnStreamReady -> must NOT get OnSequenceHeader or OnVideoFrame
    sinkA.on_ready_hook = [&]() { src.RemoveSink(&sinkA); };
    src.AddSink(&sinkA);
    src.AddSink(&sinkB);
    src.AddSink(&sinkC);
    src.AddSink(&sinkD);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC};
    const auto au_idr = MakeAnnexB({sps, pps, {0x65, 0x88, 0x01}});
    src.PushAnnexBFrame(0, 0, au_idr.data(), au_idr.size());

    EXPECT_EQ(sinkA.ready_count, 1);
    EXPECT_EQ(sinkA.sps_history.size(), static_cast<size_t>(0));
    EXPECT_EQ(sinkA.frames.size(), static_cast<size_t>(0));
    EXPECT_EQ(sinkB.frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(sinkC.frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(sinkD.frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(src.sink_count(), static_cast<size_t>(3));

    // Case B: Inside OnVideoFrame, sinkB removes BOTH itself and sinkC; sinkD must STILL receive the frame,
    // and sinkC (already unregistered before its turn) must NOT receive it!
    sinkB.on_frame_hook = [&](const gb28181::MediaFramePtr&) {
        src.RemoveSink(&sinkB);
        src.RemoveSink(&sinkC);
    };
    const auto au_p1 = MakeAnnexB({{0x41, 0x9A, 0x11}});
    src.PushAnnexBFrame(40, 40, au_p1.data(), au_p1.size());

    EXPECT_EQ(sinkB.frames.size(), static_cast<size_t>(2));
    EXPECT_EQ(sinkC.frames.size(), static_cast<size_t>(1)); // Skipped because unregistered before dispatch
    EXPECT_EQ(sinkD.frames.size(), static_cast<size_t>(2)); // Not missed!
    EXPECT_EQ(src.sink_count(), static_cast<size_t>(1));

    // Subsequent frame goes only to sinkD
    const auto au_p2 = MakeAnnexB({{0x41, 0x9A, 0x22}});
    src.PushAnnexBFrame(80, 80, au_p2.data(), au_p2.size());
    EXPECT_EQ(sinkB.frames.size(), static_cast<size_t>(2));
    EXPECT_EQ(sinkC.frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(sinkD.frames.size(), static_cast<size_t>(3));

    // Case C: Self-removal inside NotifyError
    FakeSink sinkE;
    src.AddSink(&sinkE);
    sinkD.on_error_hook = [&](int) { src.RemoveSink(&sinkD); };
    src.NotifyError(504, "timeout");
    EXPECT_EQ(sinkD.error_count, 1);
    EXPECT_EQ(sinkE.error_count, 1);
    EXPECT_EQ(src.sink_count(), static_cast<size_t>(0));

    // Case D: Mid-stream AddSink self-removal inside OnSequenceHeader must NOT invoke OnVideoFrame (UAF guard)
    FakeSink sinkF;
    sinkF.on_seq_hook = [&]() { src.RemoveSink(&sinkF); };
    src.AddSink(&sinkF);
    EXPECT_EQ(sinkF.ready_count, 1);
    EXPECT_EQ(sinkF.sps_history.size(), static_cast<size_t>(1));
    EXPECT_EQ(sinkF.frames.size(), static_cast<size_t>(0));
    EXPECT_EQ(src.sink_count(), static_cast<size_t>(0));

    // Case E: PushAnnexBFrame fan-out where sink1 removes sink3 (skipping sink2) must NOT dispatch to sink3
    FakeSink s1, s2, s3;
    src.AddSink(&s1);
    src.AddSink(&s2);
    src.AddSink(&s3);
    s1.on_frame_hook = [&](const gb28181::MediaFramePtr&) { src.RemoveSink(&s3); };
    const size_t s3_before = s3.frames.size();
    const auto au_p3 = MakeAnnexB({{0x41, 0x9A, 0x33}});
    src.PushAnnexBFrame(120, 120, au_p3.data(), au_p3.size());
    EXPECT_EQ(s3.frames.size(), s3_before);
}

// 5. Ticket 12 Cycle 3: H.265 requires VPS+SPS+PPS+IRAP to become ready; mid-stream param change clears GOP & re-emits OnVideoConfig
void TestH265VideoConfigPreVpsDropAndMidStreamChange() {
    struct H265Sink : public gb28181::MediaSink {
        std::vector<std::string> events;
        std::vector<gb28181::VideoConfig> configs;
        std::vector<gb28181::MediaFramePtr> frames;
        int legacy_seq_calls{0};

        void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {
            ++legacy_seq_calls;
        }
        void OnVideoConfig(const gb28181::VideoConfig& cfg) override {
            configs.push_back(cfg);
            events.push_back("cfg");
        }
        void OnVideoFrame(const gb28181::MediaFramePtr& frame) override {
            frames.push_back(frame);
            events.push_back(frame->is_keyframe ? "irap" : "p");
        }
        void OnStreamReady() override { events.push_back("ready"); }
        void OnStreamError(int, const char*) override { events.push_back("err"); }
    };

    gb28181::MediaSource src;
    src.SetAudioCodec(gb28181::AudioCodec::G711A);
    H265Sink h265_sink;
    FakeSink legacy_sink; // Uses default OnVideoConfig bridge (must NOT receive H.265 OnSequenceHeader!)
    src.AddSink(&h265_sink);
    src.AddSink(&legacy_sink);

    const std::vector<uint8_t> vps1 = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> sps1 = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> pps1 = {0x44, 0x01, 0xC1, 0x40};
    const std::vector<uint8_t> idr1 = {0x26, 0x01, 0x80, 0x11};
    const std::vector<uint8_t> trail = {0x00, 0x01, 0x80, 0x22};

    // Missing VPS (only SPS + PPS + IDR_W_RADL) -> MUST NOT become ready, dropped as pre-IDR
    const auto no_vps_au = MakeAnnexB({sps1, pps1, idr1});
    src.PushAnnexBFrame(0, 0, no_vps_au.data(), no_vps_au.size(), 0, 0, gb28181::VideoCodec::H265);
    EXPECT_TRUE(!src.is_ready());
    EXPECT_EQ(src.dropped_pre_idr_frames(), 1ULL);
    EXPECT_EQ(h265_sink.configs.size(), static_cast<size_t>(0));
    EXPECT_EQ(h265_sink.frames.size(), static_cast<size_t>(0));

    // VPS + CRA_NUT arrives -> now ready -> fires OnStreamReady -> OnVideoConfig -> OnVideoFrame
    const std::vector<uint8_t> cra = {0x2A, 0x01, 0x80, 0x33};
    const auto ready_au = MakeAnnexB({vps1, cra});
    src.PushAnnexBFrame(40, 40, ready_au.data(), ready_au.size(), 3600, 3600, gb28181::VideoCodec::H265);
    EXPECT_TRUE(src.is_ready());
    EXPECT_TRUE(src.video_codec() == gb28181::VideoCodec::H265);
    EXPECT_TRUE(src.audio_codec() == gb28181::AudioCodec::G711A);
    EXPECT_EQ(h265_sink.events.size(), static_cast<size_t>(3));
    if (h265_sink.events.size() == 3) {
        EXPECT_EQ(h265_sink.events[0], std::string("ready"));
        EXPECT_EQ(h265_sink.events[1], std::string("cfg"));
        EXPECT_EQ(h265_sink.events[2], std::string("irap"));
    }
    EXPECT_EQ(h265_sink.configs.size(), static_cast<size_t>(1));
    if (!h265_sink.configs.empty()) {
        EXPECT_TRUE(h265_sink.configs[0].video_codec == gb28181::VideoCodec::H265);
        EXPECT_TRUE(h265_sink.configs[0].audio_codec == gb28181::AudioCodec::G711A);
        EXPECT_TRUE(h265_sink.configs[0].vps == vps1);
        EXPECT_TRUE(h265_sink.configs[0].sps == sps1);
        EXPECT_TRUE(h265_sink.configs[0].pps == pps1);
    }
    EXPECT_EQ(h265_sink.frames.size(), static_cast<size_t>(1));
    if (!h265_sink.frames.empty()) {
        EXPECT_TRUE(h265_sink.frames[0]->codec == gb28181::VideoCodec::H265);
        EXPECT_TRUE(h265_sink.frames[0]->is_keyframe);
    }
    // Legacy sink default OnVideoConfig only bridges H.264 to OnSequenceHeader
    EXPECT_EQ(legacy_sink.sps_history.size(), static_cast<size_t>(0));

    // Push TRAIL_N non-keyframe -> GOP has 2 frames
    const auto p_au = MakeAnnexB({trail});
    src.PushAnnexBFrame(80, 80, p_au.data(), p_au.size(), 7200, 7200, gb28181::VideoCodec::H265);
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(2));

    // Mid-stream PPS change -> clears old GOP & re-emits OnVideoConfig before new IRAP
    const std::vector<uint8_t> pps2 = {0x44, 0x01, 0xC2, 0x80};
    const auto changed_au = MakeAnnexB({pps2, idr1});
    src.PushAnnexBFrame(120, 120, changed_au.data(), changed_au.size(), 10800, 10800, gb28181::VideoCodec::H265);
    EXPECT_EQ(h265_sink.configs.size(), static_cast<size_t>(2));
    if (h265_sink.configs.size() >= 2) {
        EXPECT_TRUE(h265_sink.configs[1].pps == pps2);
    }
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(1));

    // Late joiner gets updated VideoConfig (with VPS/SPS/PPS2) + only the new IRAP
    H265Sink late;
    src.AddSink(&late);
    EXPECT_EQ(late.configs.size(), static_cast<size_t>(1));
    if (!late.configs.empty()) {
        EXPECT_TRUE(late.configs[0].vps == vps1);
        EXPECT_TRUE(late.configs[0].pps == pps2);
    }
    EXPECT_EQ(late.frames.size(), static_cast<size_t>(1));
    if (!late.frames.empty()) {
        EXPECT_EQ(late.frames[0]->pts_ms, 120);
    }

    // Mid-stream codec switch (H265 -> H264 missing PPS): must drop unconfigured frame, NOT deliver empty config to late joiners,
    // and recover cleanly once full H264 SPS+PPS+IDR arrives.
    const auto h264_sps_only_idr = MakeAnnexB({{0x67, 0x42, 0xC0, 0x1F}, {0x65, 0x88, 0x01}});
    const uint64_t drops_before = src.dropped_pre_idr_frames();
    const size_t h265_frames_before = h265_sink.frames.size();
    src.PushAnnexBFrame(160, 160, h264_sps_only_idr.data(), h264_sps_only_idr.size(),
                        14400, 14400, gb28181::VideoCodec::H264);
    EXPECT_EQ(src.dropped_pre_idr_frames(), drops_before + 1ULL);
    EXPECT_EQ(h265_sink.frames.size(), h265_frames_before);
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(0));

    H265Sink join_mid_switch;
    src.AddSink(&join_mid_switch);
    EXPECT_EQ(join_mid_switch.configs.size(), static_cast<size_t>(0)); // Must NOT receive empty VideoConfig!

    const auto h264_full_idr = MakeAnnexB({{0x68, 0xCB, 0x80}, {0x65, 0x88, 0x02}});
    src.PushAnnexBFrame(200, 200, h264_full_idr.data(), h264_full_idr.size(),
                        18000, 18000, gb28181::VideoCodec::H264);
    EXPECT_EQ(join_mid_switch.configs.size(), static_cast<size_t>(1));
    EXPECT_EQ(join_mid_switch.frames.size(), static_cast<size_t>(1));
    if (!join_mid_switch.frames.empty()) {
        EXPECT_TRUE(join_mid_switch.frames[0]->codec == gb28181::VideoCodec::H264);
        EXPECT_TRUE(join_mid_switch.frames[0]->is_keyframe);
    }
}

// 6. Ticket 14 Cycle 1: PushAudioFrame drops pre-ready audio, forwards live without inflating video GOP,
//    and handles re-entrant self-unsubscribe inside OnAudioFrame safely under ASan.
void TestAudioFrameForwardingNoGopAndReentrantRemoval() {
    struct AudioTestSink : public gb28181::MediaSink {
        std::vector<gb28181::AudioFramePtr> audio_frames;
        std::function<void(const gb28181::AudioFramePtr&)> on_audio_hook;

        void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {}
        void OnVideoFrame(const gb28181::MediaFramePtr&) override {}
        void OnAudioFrame(const gb28181::AudioFramePtr& frame) override {
            audio_frames.push_back(frame);
            if (on_audio_hook) {
                on_audio_hook(frame);
            }
        }
        void OnStreamReady() override {}
        void OnStreamError(int, const char*) override {}
    };

    gb28181::MediaSource src;
    AudioTestSink sink1, sink2, sink3;
    src.AddSink(&sink1);
    src.AddSink(&sink2);
    src.AddSink(&sink3);

    const std::vector<uint8_t> pcm1(160, 0xA5);
    const std::vector<uint8_t> pcm2(160, 0x5A);

    // Before ready_: audio must NOT be forwarded.
    src.PushAudioFrame(gb28181::AudioCodec::G711A, 1000, 90000, pcm1.data(), pcm1.size());
    EXPECT_TRUE(!src.is_ready());
    EXPECT_EQ(sink1.audio_frames.size(), static_cast<size_t>(0));
    EXPECT_EQ(src.gop_frame_count(), static_cast<size_t>(0));
    EXPECT_EQ(src.gop_cached_bytes(), static_cast<size_t>(0));

    // Push H.264 SPS + PPS + IDR -> stream becomes ready.
    const auto au_idr = MakeAnnexB({{0x67, 0x42, 0xC0, 0x1F}, {0x68, 0xCB, 0x80}, {0x65, 0x88, 0x01}});
    src.PushAnnexBFrame(1000, 1000, au_idr.data(), au_idr.size(), 90000, 90000, gb28181::VideoCodec::H264);
    EXPECT_TRUE(src.is_ready());
    const size_t gop_cnt_before = src.gop_frame_count();
    const size_t gop_bytes_before = src.gop_cached_bytes();

    // Re-entrant self-removal + sibling removal inside OnAudioFrame: sink1 removes itself and sink2;
    // sink3 must still receive the audio frame, and sink2 must be skipped.
    sink1.on_audio_hook = [&](const gb28181::AudioFramePtr&) {
        src.RemoveSink(&sink1);
        src.RemoveSink(&sink2);
    };
    src.PushAudioFrame(gb28181::AudioCodec::G711A, 1020, 91800, pcm1.data(), pcm1.size());

    EXPECT_EQ(sink1.audio_frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(sink2.audio_frames.size(), static_cast<size_t>(0));
    EXPECT_EQ(sink3.audio_frames.size(), static_cast<size_t>(1));
    if (!sink3.audio_frames.empty()) {
        EXPECT_TRUE(sink3.audio_frames[0]->codec == gb28181::AudioCodec::G711A);
        EXPECT_EQ(sink3.audio_frames[0]->sample_rate, 8000u);
        EXPECT_EQ(sink3.audio_frames[0]->channels, 1u);
        EXPECT_EQ(sink3.audio_frames[0]->pts_ms, 1020);
        EXPECT_EQ(sink3.audio_frames[0]->pts_90k, 91800);
        EXPECT_TRUE(sink3.audio_frames[0]->payload == pcm1);
    }
    // Video GOP cache must remain completely untouched by audio frames.
    EXPECT_EQ(src.gop_frame_count(), gop_cnt_before);
    EXPECT_EQ(src.gop_cached_bytes(), gop_bytes_before);

    // Subsequent audio frame reaches only sink3.
    src.PushAudioFrame(gb28181::AudioCodec::G711U, 1040, 93600, pcm2.data(), pcm2.size());
    EXPECT_EQ(sink1.audio_frames.size(), static_cast<size_t>(1));
    EXPECT_EQ(sink2.audio_frames.size(), static_cast<size_t>(0));
    EXPECT_EQ(sink3.audio_frames.size(), static_cast<size_t>(2));
    EXPECT_EQ(src.gop_frame_count(), gop_cnt_before);
    EXPECT_EQ(src.gop_cached_bytes(), gop_bytes_before);
}

} // namespace

int main() {
    TestPreIdrDropColdStartAndMidStreamReplay();
    TestMidStreamSpsPpsChange();
    TestBoundedGopCacheByteCap();
    TestReentrantSinkRemovalSafety();
    TestH265VideoConfigPreVpsDropAndMidStreamChange();
    TestAudioFrameForwardingNoGopAndReentrantRemoval();

    if (g_failures == 0) {
        std::cout << "[PASS] test_media_source\n";
        return 0;
    }
    std::cerr << "[FAIL] test_media_source: " << g_failures << " failures\n";
    return 1;
}
