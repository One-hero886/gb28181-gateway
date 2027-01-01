#include "common/base64.h"
#include "demux/ps_demuxer.h"
#include "media/media_source.h"
#include "ps_test_helpers.h"
#include "rtsp/rtsp_sdp.h"

#include <cstdint>
#include <cstdio>
#include <string>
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

struct CaptureSink : public gb28181::MediaSink {
    std::vector<gb28181::MediaFramePtr> frames;
    void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {}
    void OnVideoFrame(const gb28181::MediaFramePtr& frame) override { frames.push_back(frame); }
    void OnStreamReady() override {}
    void OnStreamError(int, const char*) override {}
};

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

// 1. SPEC-v2 E3 + RFC 4648 fixed Base64 test vectors
void TestBase64FixedVectors() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    EXPECT_EQ(gb28181::Base64Encode(sps), std::string("Z0LAHw=="));
    EXPECT_EQ(gb28181::Base64Encode(pps), std::string("aMuAzLI="));

    // Padding boundaries: 0, 1, 2, 3 bytes (RFC 4648 §10)
    EXPECT_EQ(gb28181::Base64Encode(nullptr, 0), std::string(""));
    EXPECT_EQ(gb28181::Base64Encode(std::vector<uint8_t>{}), std::string(""));
    EXPECT_EQ(gb28181::Base64Encode(std::vector<uint8_t>{0x4D}), std::string("TQ=="));
    EXPECT_EQ(gb28181::Base64Encode(std::vector<uint8_t>{0x4D, 0x61}), std::string("TWE="));
    EXPECT_EQ(gb28181::Base64Encode(std::vector<uint8_t>{0x4D, 0x61, 0x6E}), std::string("TWFu"));
}

// 2. SPEC-v2 E3 fixed RTSP SDP fixture
void TestBuildRtspSdpFixedFixture() {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};

    const std::string sdp = gb28181::BuildRtspSdp(
        "34020000001310000001", "123.57.71.72", sps, pps, 96, "trackID=0");

    EXPECT_TRUE(sdp.find("v=0\r\n") == 0);
    EXPECT_TRUE(sdp.find("o=- 0 0 IN IP4 123.57.71.72\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("s=34020000001310000001\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("c=IN IP4 0.0.0.0\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("t=0 0\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=control:*\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("m=video 0 RTP/AVP 96\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=rtpmap:96 H264/90000\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=fmtp:96 packetization-mode=1;profile-level-id=42C01F;"
                         "sprop-parameter-sets=Z0LAHw==,aMuAzLI=\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=control:trackID=0\r\n") != std::string::npos);

    // Fallback when SPS is short/empty (no OOB read) & default server IP when empty
    const std::string fallback_sdp = gb28181::BuildRtspSdp("live", "", {0x67, 0x42}, {}, 97, "trackID=0");
    EXPECT_TRUE(fallback_sdp.find("o=- 0 0 IN IP4 0.0.0.0\r\n") != std::string::npos);
    EXPECT_TRUE(fallback_sdp.find("m=video 0 RTP/AVP 97\r\n") != std::string::npos);
    EXPECT_TRUE(fallback_sdp.find("profile-level-id=42001F") != std::string::npos);

    // Ticket 13 Cycle 2: H.265 VideoConfig SDP (RFC 7798 sprop-vps/sprop-sps/sprop-pps)
    gb28181::VideoConfig h265_cfg;
    h265_cfg.video_codec = gb28181::VideoCodec::H265;
    h265_cfg.vps = {0x40, 0x01, 0x0C, 0x80};
    h265_cfg.sps = {0x42, 0x01, 0x60, 0x80};
    h265_cfg.pps = {0x44, 0x01, 0xC1, 0x40};
    const std::string h265_sdp = gb28181::BuildRtspSdp(
        "34020000001310000001", "123.57.71.72", h265_cfg, 96, "trackID=0");
    EXPECT_TRUE(h265_sdp.find("m=video 0 RTP/AVP 96\r\n") != std::string::npos);
    EXPECT_TRUE(h265_sdp.find("a=rtpmap:96 H265/90000\r\n") != std::string::npos);
    EXPECT_TRUE(h265_sdp.find("a=fmtp:96 sprop-vps=QAEMgA==; sprop-sps=QgFggA==; sprop-pps=RAHBQA==\r\n") !=
                std::string::npos);
    EXPECT_TRUE(h265_sdp.find("a=control:trackID=0\r\n") != std::string::npos);
    EXPECT_TRUE(h265_sdp.find("H264") == std::string::npos);
    EXPECT_TRUE(h265_sdp.find("sprop-parameter-sets") == std::string::npos);

    // H.264 VideoConfig overload produces identical SDP to the v2 6-arg overload (no m=audio)
    gb28181::VideoConfig h264_cfg;
    h264_cfg.video_codec = gb28181::VideoCodec::H264;
    h264_cfg.audio_codec = gb28181::AudioCodec::None;
    h264_cfg.sps = sps;
    h264_cfg.pps = pps;
    EXPECT_EQ(gb28181::BuildRtspSdp("34020000001310000001", "123.57.71.72", h264_cfg, 96, "trackID=0"),
              sdp);
    EXPECT_TRUE(h265_sdp.find("m=audio") == std::string::npos);
    EXPECT_TRUE(h265_sdp.find("trackID=1") == std::string::npos);

    // Ticket 14 Cycle 2: Dual-track SDP (H.264+PCMA, H.265+PCMA, H.265+PCMU)
    gb28181::VideoConfig h264_pcma = h264_cfg;
    h264_pcma.audio_codec = gb28181::AudioCodec::G711A;
    const std::string sdp_h264_pcma =
        gb28181::BuildRtspSdp("34020000001310000001", "123.57.71.72", h264_pcma, 96, "trackID=0");
    EXPECT_EQ(sdp_h264_pcma,
              sdp + "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:trackID=1\r\n");

    gb28181::VideoConfig h265_pcma = h265_cfg;
    h265_pcma.audio_codec = gb28181::AudioCodec::G711A;
    const std::string sdp_h265_pcma =
        gb28181::BuildRtspSdp("34020000001310000001", "123.57.71.72", h265_pcma, 96, "trackID=0");
    EXPECT_EQ(sdp_h265_pcma,
              h265_sdp + "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:trackID=1\r\n");

    gb28181::VideoConfig h265_pcmu = h265_cfg;
    h265_pcmu.audio_codec = gb28181::AudioCodec::G711U;
    const std::string sdp_h265_pcmu =
        gb28181::BuildRtspSdp("34020000001310000001", "123.57.71.72", h265_pcmu, 96, "trackID=0");
    EXPECT_EQ(sdp_h265_pcmu,
              h265_sdp + "m=audio 0 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=control:trackID=1\r\n");
}

// 3. 90kHz pts_90k/dts_90k passthrough (exact non-ms ticks, B-frame, v1 default fallback, PsDemuxer wrap)
void TestMediaFrame90kPassthrough() {
    gb28181::MediaSource src;
    CaptureSink sink;
    src.AddSink(&sink);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01};
    const std::vector<uint8_t> p_slice = {0x41, 0x9A, 0x01, 0x02};

    // Non-integer-ms 29.97fps tick: 3003 / 90 = 33ms, but pts_90k MUST remain 3003 (not 2970)
    const auto au0 = MakeAnnexB({sps, pps, idr});
    src.PushAnnexBFrame(33, 33, au0.data(), au0.size(), 3003, 3003);

    // B-frame reordering: pts_90k = 10800 (120ms), dts_90k = 3600 (40ms)
    const auto au1 = MakeAnnexB({p_slice});
    src.PushAnnexBFrame(120, 40, au1.data(), au1.size(), 10800, 3600);

    // v1 4-arg caller fallback: derives pts_90k = pts_ms * 90, dts_90k = dts_ms * 90
    src.PushAnnexBFrame(80, 80, au1.data(), au1.size());

    EXPECT_EQ(sink.frames.size(), static_cast<size_t>(3));
    if (sink.frames.size() == 3) {
        EXPECT_EQ(sink.frames[0]->pts_ms, 33);
        EXPECT_EQ(sink.frames[0]->dts_ms, 33);
        EXPECT_EQ(sink.frames[0]->pts_90k, 3003);
        EXPECT_EQ(sink.frames[0]->dts_90k, 3003);

        EXPECT_EQ(sink.frames[1]->pts_ms, 120);
        EXPECT_EQ(sink.frames[1]->dts_ms, 40);
        EXPECT_EQ(sink.frames[1]->pts_90k, 10800);
        EXPECT_EQ(sink.frames[1]->dts_90k, 3600);

        EXPECT_EQ(sink.frames[2]->pts_ms, 80);
        EXPECT_EQ(sink.frames[2]->dts_ms, 80);
        EXPECT_EQ(sink.frames[2]->pts_90k, 7200);
        EXPECT_EQ(sink.frames[2]->dts_90k, 7200);
    }

    // Mid-stream replay preserves exact 90kHz timestamps via zero-copy shared MediaFramePtr
    CaptureSink late_sink;
    src.AddSink(&late_sink);
    EXPECT_EQ(late_sink.frames.size(), static_cast<size_t>(3));
    if (late_sink.frames.size() == 3) {
        EXPECT_EQ(late_sink.frames[0]->pts_90k, 3003);
        EXPECT_EQ(late_sink.frames[1]->pts_90k, 10800);
        EXPECT_EQ(late_sink.frames[1]->dts_90k, 3600);
    }

    // PsDemuxer -> MediaSource integration with 33-bit wrap-around + exact 90kHz
    gb28181::MediaSource ps_src;
    CaptureSink ps_sink;
    ps_src.AddSink(&ps_sink);

    gb28181::PsDemuxer demuxer([&](const gb28181::PsVideoFrame& f) {
        ps_src.PushAnnexBFrame(f.pts_ms, f.dts_ms,
                               f.annexb_data.data(), f.annexb_data.size(),
                               f.pts_90k, f.dts_90k);
    });

    const int64_t ts_before_wrap = (1LL << 33) - 1800; // 8589932792
    const int64_t ts_after_wrap_raw = 1800;            // wraps across 2^33 -> unwrapped = 2^33 + 1800
    const auto pes1 = gb28181_test::BuildPes(0xE0, ts_before_wrap, ts_before_wrap, au0);
    const auto pes2 = gb28181_test::BuildPes(0xE0, ts_after_wrap_raw, ts_after_wrap_raw, au1);
    demuxer.Feed(pes1.data(), pes1.size());
    demuxer.Feed(pes2.data(), pes2.size());
    demuxer.Flush();

    EXPECT_EQ(ps_sink.frames.size(), static_cast<size_t>(2));
    if (ps_sink.frames.size() == 2) {
        EXPECT_EQ(ps_sink.frames[0]->pts_90k, ts_before_wrap);
        EXPECT_EQ(ps_sink.frames[1]->pts_90k, (1LL << 33) + ts_after_wrap_raw);
        EXPECT_EQ(ps_sink.frames[1]->pts_90k - ps_sink.frames[0]->pts_90k, 3600);
    }
}

} // namespace

int main() {
    TestBase64FixedVectors();
    TestBuildRtspSdpFixedFixture();
    TestMediaFrame90kPassthrough();

    if (g_failures == 0) {
        std::printf("ALL test_rtsp_sdp_base64 PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_rtsp_sdp_base64 FAILED with %d failure(s)\n", g_failures);
    return 1;
}
