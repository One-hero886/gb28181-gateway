#include "rtsp/rtsp_codec.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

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

using gb28181::BuildRtspResponse;
using gb28181::ParseRtspRequest;
using gb28181::ParseRtspTransport;
using gb28181::RouteRtspUri;
using gb28181::RtpTransportMode;
using gb28181::RtspParseStatus;
using gb28181::RtspRequest;
using gb28181::RtspRoute;
using gb28181::RtspRouteKind;
using gb28181::RtspTransportKind;
using gb28181::TryConsumeRtspInterleaved;

constexpr const char* kCh1 = "34020000001310000001";

// 1. Incremental parsing: partial reads, pipelined sticky requests, all 6 RTSP methods + Content-Length
void TestIncrementalAndMethods() {
    const std::string req1 =
        "OPTIONS rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\n"
        "CSeq: 1\r\n"
        "User-Agent: Lavf61.1.100\r\n\r\n";
    const std::string req2 =
        "GET_PARAMETER rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\n"
        "cseq: 2\r\n"
        "Session: 99887766;timeout=60\r\n"
        "Content-Length: 4\r\n\r\n"
        "ping";

    // Byte-by-byte partial read of req1
    RtspRequest out;
    size_t consumed = 0;
    for (size_t i = 1; i < req1.size(); ++i) {
        EXPECT_EQ(ParseRtspRequest(std::string_view(req1.data(), i), out, consumed),
                  RtspParseStatus::Incomplete);
        EXPECT_EQ(consumed, static_cast<size_t>(0));
    }

    // Sticky buffer with req1 + partial req2
    const std::string sticky = req1 + req2.substr(0, req2.size() - 2);
    EXPECT_EQ(ParseRtspRequest(sticky, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(consumed, req1.size());
    EXPECT_EQ(out.method, std::string("OPTIONS"));
    EXPECT_EQ(out.uri, std::string("rtsp://127.0.0.1:8554/live/34020000001310000001"));
    EXPECT_EQ(out.version, std::string("RTSP/1.0"));
    EXPECT_TRUE(out.cseq.has_value() && *out.cseq == 1u);
    EXPECT_TRUE(out.GetHeader("user-agent").has_value() &&
                *out.GetHeader("user-agent") == "Lavf61.1.100");

    // Partial body of req2 -> Incomplete
    EXPECT_EQ(ParseRtspRequest(std::string_view(sticky).substr(consumed), out, consumed),
              RtspParseStatus::Incomplete);

    // Complete req2 with body and Session;timeout=60 stripped cleanly
    EXPECT_EQ(ParseRtspRequest(req2, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(consumed, req2.size());
    EXPECT_EQ(out.method, std::string("GET_PARAMETER"));
    EXPECT_TRUE(out.cseq.has_value() && *out.cseq == 2u);
    EXPECT_EQ(out.session, std::string("99887766"));
    EXPECT_EQ(out.body, std::string("ping"));

    // DESCRIBE / SETUP / PLAY / TEARDOWN headers extracted
    const std::string setup_req =
        "SETUP rtsp://127.0.0.1:8554/live/34020000001310000001/trackID=0 RTSP/1.0\r\n"
        "CSeq: 3\r\n"
        "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(setup_req, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(out.method, std::string("SETUP"));
    EXPECT_EQ(out.transport, std::string("RTP/AVP/TCP;unicast;interleaved=0-1"));

    const std::string describe_req =
        "DESCRIBE rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\n"
        "CSeq: 4\r\n"
        "Accept: application/sdp\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(describe_req, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(out.method, std::string("DESCRIBE"));
    EXPECT_TRUE(out.GetHeader("Accept").has_value() && *out.GetHeader("Accept") == "application/sdp");

    const std::string play_req =
        "PLAY rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\n"
        "CSeq: 5\r\nSession: ABC123\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(play_req, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(out.method, std::string("PLAY"));
    EXPECT_EQ(out.session, std::string("ABC123"));

    const std::string teardown_req =
        "TEARDOWN rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\n"
        "CSeq: 6\r\nSession: ABC123\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(teardown_req, out, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(out.method, std::string("TEARDOWN"));
}

// 2. Oversized header, malformed syntax, invalid CSeq, NUL injection, oversized body
void TestMalformedAndLimits() {
    RtspRequest out;
    size_t consumed = 0;

    // Header > 8KB rejected (both without terminator and with terminator)
    const std::string huge_partial = "OPTIONS * RTSP/1.0\r\nX-Pad: " + std::string(9000, 'A');
    EXPECT_EQ(ParseRtspRequest(huge_partial, out, consumed), RtspParseStatus::TooLarge);
    EXPECT_EQ(ParseRtspRequest(huge_partial + "\r\n\r\n", out, consumed), RtspParseStatus::TooLarge);

    // Exact max_header_bytes (8192) boundary: valid 8192B header succeeds, 8192B without terminator is TooLarge
    {
        const std::string prefix = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nX-Pad: ";
        const size_t pad_len = gb28181::kDefaultMaxRtspHeaderBytes - prefix.size() - 4u;
        const std::string exact_valid = prefix + std::string(pad_len, 'B') + "\r\n\r\n";
        EXPECT_EQ(exact_valid.size(), gb28181::kDefaultMaxRtspHeaderBytes);
        EXPECT_EQ(ParseRtspRequest(exact_valid, out, consumed), RtspParseStatus::Complete);
        EXPECT_EQ(consumed, exact_valid.size());

        const std::string exact_incomplete = prefix + std::string(pad_len + 4u, 'B');
        EXPECT_EQ(exact_incomplete.size(), gb28181::kDefaultMaxRtspHeaderBytes);
        EXPECT_EQ(ParseRtspRequest(exact_incomplete, out, consumed), RtspParseStatus::TooLarge);
    }

    // Conflicting duplicate Content-Length (request smuggling guard) -> Invalid
    EXPECT_EQ(ParseRtspRequest(
                  "GET_PARAMETER * RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 4\r\nContent-Length: 8\r\n\r\n12345678",
                  out, consumed),
              RtspParseStatus::Invalid);

    // Bare LF inside header value -> Invalid
    EXPECT_EQ(ParseRtspRequest(
                  "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nX-Test: foo\nbar\r\n\r\n",
                  out, consumed),
              RtspParseStatus::Invalid);

    // Wrong protocol version
    EXPECT_EQ(ParseRtspRequest("GET /live/34020000001310000001 HTTP/1.1\r\nCSeq: 1\r\n\r\n", out, consumed),
              RtspParseStatus::Invalid);

    // Non-numeric CSeq
    EXPECT_EQ(ParseRtspRequest("OPTIONS * RTSP/1.0\r\nCSeq: abc\r\n\r\n", out, consumed),
              RtspParseStatus::Invalid);

    // Malformed header without colon
    EXPECT_EQ(ParseRtspRequest("OPTIONS * RTSP/1.0\r\nBadHeaderLine\r\n\r\n", out, consumed),
              RtspParseStatus::Invalid);

    // NUL byte inside request
    std::string with_nul = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    with_nul[10] = '\0';
    EXPECT_EQ(ParseRtspRequest(with_nul, out, consumed), RtspParseStatus::Invalid);

    // Excessive Content-Length rejected as TooLarge
    const std::string huge_cl =
        "GET_PARAMETER * RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 999999\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(huge_cl, out, consumed), RtspParseStatus::TooLarge);

    // Missing CSeq parses syntactically as Complete with cseq == nullopt so server can reply 400
    const std::string no_cseq = "OPTIONS * RTSP/1.0\r\n\r\n";
    EXPECT_EQ(ParseRtspRequest(no_cseq, out, consumed), RtspParseStatus::Complete);
    EXPECT_TRUE(!out.cseq.has_value());
}

// 3. Interleaved '$' RTCP frame consumption on TCP control connection
void TestInterleavedConsume() {
    uint8_t ch = 0xFF;
    std::string_view payload;
    size_t consumed = 0;

    // Non-'$' input returns Invalid
    EXPECT_EQ(TryConsumeRtspInterleaved("OPTIONS *", ch, payload, consumed), RtspParseStatus::Invalid);

    // Partial header (<4 bytes) -> Incomplete
    const char partial_hdr[] = {'$', '\x01', '\x00'};
    EXPECT_EQ(TryConsumeRtspInterleaved(std::string_view(partial_hdr, 3), ch, payload, consumed),
              RtspParseStatus::Incomplete);

    // Complete '$' frame on channel 1 (len=4, payload="RTCP") followed by an RTSP request
    std::string buf;
    buf.push_back('$');
    buf.push_back('\x01');
    buf.push_back('\x00');
    buf.push_back('\x04');
    buf += "RTCP";
    buf += "TEARDOWN rtsp://127.0.0.1:8554/live/34020000001310000001 RTSP/1.0\r\nCSeq: 9\r\n\r\n";

    // Partial payload (missing last byte of RTCP) -> Incomplete
    EXPECT_EQ(TryConsumeRtspInterleaved(std::string_view(buf.data(), 7), ch, payload, consumed),
              RtspParseStatus::Incomplete);

    // Complete consumption -> channel=1, payload="RTCP", consumed=8
    EXPECT_EQ(TryConsumeRtspInterleaved(buf, ch, payload, consumed), RtspParseStatus::Complete);
    EXPECT_EQ(ch, static_cast<uint8_t>(1));
    EXPECT_EQ(payload, std::string_view("RTCP"));
    EXPECT_EQ(consumed, static_cast<size_t>(8));

    // Following RTSP request parses cleanly right after '$' frame
    RtspRequest req;
    size_t req_consumed = 0;
    EXPECT_EQ(ParseRtspRequest(std::string_view(buf).substr(consumed), req, req_consumed),
              RtspParseStatus::Complete);
    EXPECT_EQ(req.method, std::string("TEARDOWN"));
    EXPECT_TRUE(req.cseq.has_value() && *req.cseq == 9u);
}

// 4. URI routing, trackID, query transport override, and path traversal defense
void TestRouteRtspUri() {
    // Wildcard OPTIONS *
    {
        const RtspRoute r = RouteRtspUri("*");
        EXPECT_EQ(r.kind, RtspRouteKind::Wildcard);
    }
    // Standard full RTSP URL
    {
        const RtspRoute r = RouteRtspUri("rtsp://123.57.71.72:8554/live/34020000001310000001");
        EXPECT_EQ(r.kind, RtspRouteKind::LiveStream);
        EXPECT_EQ(r.channel_id, std::string(kCh1));
        EXPECT_TRUE(!r.track_id.has_value());
        EXPECT_TRUE(!r.transport_override.has_value());
    }
    // Trailing slash (/live/<ch>/) from RFC 2326 Content-Base resolution (FFmpeg/VLC PLAY/TEARDOWN)
    {
        const RtspRoute r = RouteRtspUri("rtsp://123.57.71.72:8554/live/34020000001310000001/");
        EXPECT_EQ(r.kind, RtspRouteKind::LiveStream);
        EXPECT_EQ(r.channel_id, std::string(kCh1));
        EXPECT_TRUE(!r.track_id.has_value());
    }
    // Double trailing slash (/live/<ch>//) still rejected as NotFound
    EXPECT_EQ(RouteRtspUri("rtsp://123.57.71.72:8554/live/34020000001310000001//").kind,
              RtspRouteKind::NotFound);
    // SETUP URL with /trackID=0 and ?transport=tcp
    {
        const RtspRoute r = RouteRtspUri(
            "RTSP://127.0.0.1:8554/live/34020000001310000001/trackID=0?transport=tcp");
        EXPECT_EQ(r.kind, RtspRouteKind::LiveStream);
        EXPECT_EQ(r.channel_id, std::string(kCh1));
        EXPECT_TRUE(r.track_id.has_value() && *r.track_id == "trackID=0");
        EXPECT_TRUE(r.transport_override.has_value() &&
                    *r.transport_override == RtpTransportMode::TcpPassive);
    }
    // Query ?transport=udp without trackID
    {
        const RtspRoute r = RouteRtspUri("rtsp://127.0.0.1/live/34020000001310000001?transport=udp");
        EXPECT_EQ(r.kind, RtspRouteKind::LiveStream);
        EXPECT_EQ(r.channel_id, std::string(kCh1));
        EXPECT_TRUE(r.transport_override.has_value() &&
                    *r.transport_override == RtpTransportMode::Udp);
    }
    // Invalid query transport value -> BadRequest
    {
        const RtspRoute r = RouteRtspUri("rtsp://127.0.0.1/live/34020000001310000001?transport=quic");
        EXPECT_EQ(r.kind, RtspRouteKind::BadRequest);
    }
    // Invalid channel ID (not 20 digits) -> BadRequest
    {
        const RtspRoute r = RouteRtspUri("rtsp://127.0.0.1:8554/live/short_id");
        EXPECT_EQ(r.kind, RtspRouteKind::BadRequest);
    }
    // Path traversal & encoded traversal & backslash -> BadRequest
    EXPECT_EQ(RouteRtspUri("rtsp://127.0.0.1:8554/live/../etc/passwd").kind, RtspRouteKind::BadRequest);
    EXPECT_EQ(RouteRtspUri("rtsp://127.0.0.1:8554/live/%2e%2e/34020000001310000001").kind, RtspRouteKind::BadRequest);
    EXPECT_EQ(RouteRtspUri("rtsp://127.0.0.1:8554/live/34020000001310000001%2ftrackID=0").kind, RtspRouteKind::BadRequest);
    EXPECT_EQ(RouteRtspUri("rtsp://127.0.0.1:8554/live\\34020000001310000001").kind, RtspRouteKind::BadRequest);
    // Unknown prefix -> NotFound
    EXPECT_EQ(RouteRtspUri("rtsp://127.0.0.1:8554/vod/34020000001310000001").kind, RtspRouteKind::NotFound);
}

// 5. Transport header parsing: TCP Interleaved, UDP unicast, multi-proposal, rejections
void TestParseRtspTransport() {
    // TCP Interleaved explicit 0-1
    {
        const auto t = ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=0-1");
        EXPECT_TRUE(t.has_value());
        if (t.has_value()) {
            EXPECT_EQ(t->kind, RtspTransportKind::TcpInterleaved);
            EXPECT_EQ(t->interleaved_rtp_ch, static_cast<uint8_t>(0));
            EXPECT_EQ(t->interleaved_rtcp_ch, static_cast<uint8_t>(1));
        }
    }
    // TCP Interleaved without explicit interleaved= defaults to 0-1
    {
        const auto t = ParseRtspTransport("RTP/AVP/TCP;unicast");
        EXPECT_TRUE(t.has_value());
        if (t.has_value()) {
            EXPECT_EQ(t->kind, RtspTransportKind::TcpInterleaved);
            EXPECT_EQ(t->interleaved_rtp_ch, static_cast<uint8_t>(0));
            EXPECT_EQ(t->interleaved_rtcp_ch, static_cast<uint8_t>(1));
        }
    }
    // UDP unicast with client_port range
    {
        const auto t = ParseRtspTransport("RTP/AVP;unicast;client_port=50000-50001");
        EXPECT_TRUE(t.has_value());
        if (t.has_value()) {
            EXPECT_EQ(t->kind, RtspTransportKind::UdpUnicast);
            EXPECT_EQ(t->client_rtp_port, static_cast<uint16_t>(50000));
            EXPECT_EQ(t->client_rtcp_port, static_cast<uint16_t>(50001));
        }
    }
    // UDP unicast explicit RTP/AVP/UDP with single client_port
    {
        const auto t = ParseRtspTransport("RTP/AVP/UDP;unicast;client_port=6000");
        EXPECT_TRUE(t.has_value());
        if (t.has_value()) {
            EXPECT_EQ(t->kind, RtspTransportKind::UdpUnicast);
            EXPECT_EQ(t->client_rtp_port, static_cast<uint16_t>(6000));
            EXPECT_EQ(t->client_rtcp_port, static_cast<uint16_t>(6001));
        }
    }
    // Multi-proposal: first is unsupported multicast, second is TCP interleaved -> selects second!
    {
        const auto t = ParseRtspTransport(
            "RTP/AVP;multicast;ttl=16, RTP/AVP/TCP;unicast;interleaved=2-3");
        EXPECT_TRUE(t.has_value());
        if (t.has_value()) {
            EXPECT_EQ(t->kind, RtspTransportKind::TcpInterleaved);
            EXPECT_EQ(t->interleaved_rtp_ch, static_cast<uint8_t>(2));
            EXPECT_EQ(t->interleaved_rtcp_ch, static_cast<uint8_t>(3));
        }
    }
    // Explicit mode="PLAY" accepted; mode="RECORD" rejected (v2 out of scope)
    EXPECT_TRUE(ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"PLAY\"").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"RECORD\"").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=0-1;mode=record").has_value());

    // Rejections: multicast-only, UDP missing client_port, port=0, out-of-range, reversed/colliding pairs
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;multicast").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast;client_port=0-1").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast;client_port=70000-70001").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast;client_port=50001-50000").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast;client_port=5000-5000").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP;unicast;client_port=65535").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=256-257").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=3-1").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=0-0").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RTP/AVP/TCP;unicast;interleaved=255").has_value());
    EXPECT_TRUE(!ParseRtspTransport("RAW/RAW/UDP;unicast;client_port=5000-5001").has_value());
}

// 6. Response builder formatting
void TestBuildRtspResponse() {
    const std::string r1 = BuildRtspResponse(
        200, "OK", 1,
        {{"Public", "OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER"}});
    EXPECT_EQ(r1, std::string(
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 1\r\n"
        "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n"
        "\r\n"));

    const std::string body = "v=0\r\n";
    const std::string r2 = BuildRtspResponse(
        200, "OK", 2,
        {{"Content-Type", "application/sdp"}},
        body);
    EXPECT_EQ(r2, std::string(
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 2\r\n"
        "Content-Type: application/sdp\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "v=0\r\n"));
}

} // namespace

int main() {
    TestIncrementalAndMethods();
    TestMalformedAndLimits();
    TestInterleavedConsume();
    TestRouteRtspUri();
    TestParseRtspTransport();
    TestBuildRtspResponse();

    if (g_failures == 0) {
        std::printf("ALL test_rtsp_codec PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_rtsp_codec FAILED with %d failure(s)\n", g_failures);
    return 1;
}
