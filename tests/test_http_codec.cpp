#include "http_flv/http_codec.h"
#include "sip/device_manager.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);             \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

#define EXPECT_EQ(a, b)                                                              \
    do {                                                                             \
        const auto lhs_ = (a);                                                       \
        const auto rhs_ = (b);                                                       \
        if (lhs_ != rhs_) {                                                          \
            std::fprintf(stderr, "FAIL line %d: %s != %s\n", __LINE__, #a, #b);      \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

// Edge 4a: Incremental parsing of partial/split HTTP requests + oversized/malformed rejection.
void TestIncrementalHttpParsing() {
    gb28181::HttpRequest req;
    size_t consumed = 0;

    // Partial request arrives in 3 TCP fragments.
    std::string buf = "GET /live/34020000001320000001.flv?t=1 ";
    EXPECT_EQ(gb28181::ParseHttpRequest(buf, req, consumed), gb28181::HttpParseStatus::Incomplete);

    buf += "HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n";
    EXPECT_EQ(gb28181::ParseHttpRequest(buf, req, consumed), gb28181::HttpParseStatus::Incomplete);

    buf += "User-Agent: flv.js\r\n\r\n";
    EXPECT_EQ(gb28181::ParseHttpRequest(buf, req, consumed), gb28181::HttpParseStatus::Complete);
    EXPECT_EQ(consumed, buf.size());
    EXPECT_EQ(req.method, "GET");
    EXPECT_EQ(req.target, "/live/34020000001320000001.flv?t=1");
    EXPECT_EQ(req.path, "/live/34020000001320000001.flv");
    EXPECT_EQ(req.version, "HTTP/1.1");

    // Oversized incomplete header must return TooLarge immediately (DoS protection).
    const std::string huge(200, 'A');
    EXPECT_EQ(gb28181::ParseHttpRequest(huge, req, consumed, 128), gb28181::HttpParseStatus::TooLarge);

    // Oversized complete header must also return TooLarge.
    const std::string huge_complete = "GET / HTTP/1.1\r\nX-Pad: " + std::string(150, 'x') + "\r\n\r\n";
    EXPECT_EQ(gb28181::ParseHttpRequest(huge_complete, req, consumed, 128), gb28181::HttpParseStatus::TooLarge);

    // Malformed request line / bad HTTP version / NUL byte / malformed header line -> Invalid.
    EXPECT_EQ(gb28181::ParseHttpRequest("BADLINE\r\n\r\n", req, consumed), gb28181::HttpParseStatus::Invalid);
    EXPECT_EQ(gb28181::ParseHttpRequest("GET / HTTP/2.0\r\n\r\n", req, consumed), gb28181::HttpParseStatus::Invalid);
    EXPECT_EQ(gb28181::ParseHttpRequest("GET relative HTTP/1.1\r\n\r\n", req, consumed), gb28181::HttpParseStatus::Invalid);
    EXPECT_EQ(gb28181::ParseHttpRequest("GET / HTTP/1.1\r\nBadHeaderNoColon\r\n\r\n", req, consumed),
              gb28181::HttpParseStatus::Invalid);
    std::string with_nul = "GET /live/3402";
    with_nul.push_back('\0');
    with_nul += " HTTP/1.1\r\n\r\n";
    EXPECT_EQ(gb28181::ParseHttpRequest(with_nul, req, consumed), gb28181::HttpParseStatus::Invalid);
}

// Edge 4b: Routing, path traversal blocking, DeviceID validation, OPTIONS 204, non-GET 405.
void TestRoutingAndSecurityGuards() {
    auto route_raw = [](const std::string& method, const std::string& path) {
        gb28181::HttpRequest req;
        req.method = method;
        req.target = path;
        req.path = path;
        req.version = "HTTP/1.1";
        return gb28181::RouteHttpRequest(req);
    };

    // Valid GET routes (including ?audio=1|0 and combined ?transport=tcp&audio=1).
    {
        const auto r = route_raw("GET", "/live/34020000001320000001.flv");
        EXPECT_EQ(r.kind, gb28181::HttpRouteKind::LiveFlv);
        EXPECT_EQ(r.device_id, "34020000001320000001");
        EXPECT_TRUE(!r.enable_audio);
    }
    auto route_target = [](const std::string& target) {
        gb28181::HttpRequest req;
        req.method = "GET";
        req.target = target;
        const size_t q = target.find('?');
        req.path = (q == std::string::npos) ? target : target.substr(0, q);
        req.version = "HTTP/1.1";
        return gb28181::RouteHttpRequest(req);
    };
    {
        const auto r = route_target("/live/34020000001320000001.flv?audio=1");
        EXPECT_EQ(r.kind, gb28181::HttpRouteKind::LiveFlv);
        EXPECT_TRUE(r.enable_audio);
    }
    {
        const auto r = route_target("/live/34020000001320000001.flv?transport=tcp&audio=1");
        EXPECT_EQ(r.kind, gb28181::HttpRouteKind::LiveFlv);
        EXPECT_TRUE(r.enable_audio);
        EXPECT_TRUE(r.transport_override.has_value() &&
                    *r.transport_override == gb28181::RtpTransportMode::TcpPassive);
    }
    {
        const auto r = route_target("/live/34020000001320000001.flv?audio=0");
        EXPECT_EQ(r.kind, gb28181::HttpRouteKind::LiveFlv);
        EXPECT_TRUE(!r.enable_audio);
    }
    EXPECT_EQ(route_target("/live/34020000001320000001.flv?audio=yes").kind,
              gb28181::HttpRouteKind::BadRequest);
    EXPECT_EQ(route_target("/live/34020000001320000001.flv?audio=").kind,
              gb28181::HttpRouteKind::BadRequest);
    EXPECT_EQ(route_target("/live/34020000001320000001.flv?audio").kind,
              gb28181::HttpRouteKind::BadRequest);
    EXPECT_EQ(route_raw("GET", "/api/streams").kind, gb28181::HttpRouteKind::ApiStreams);
    EXPECT_EQ(route_raw("GET", "/").kind, gb28181::HttpRouteKind::IndexHtml);
    EXPECT_EQ(route_raw("GET", "/index.html").kind, gb28181::HttpRouteKind::IndexHtml);
    EXPECT_EQ(route_raw("GET", "/unknown").kind, gb28181::HttpRouteKind::NotFound);

    // OPTIONS preflight -> 204 (not 405), except path traversal still rejected as 400.
    EXPECT_EQ(route_raw("OPTIONS", "/live/34020000001320000001.flv").kind,
              gb28181::HttpRouteKind::OptionsPreflight);
    EXPECT_EQ(route_raw("OPTIONS", "/api/streams").kind, gb28181::HttpRouteKind::OptionsPreflight);
    EXPECT_EQ(route_raw("OPTIONS", "/../etc/passwd").kind, gb28181::HttpRouteKind::BadRequest);

    // Other non-GET methods -> 405 Method Not Allowed.
    EXPECT_EQ(route_raw("POST", "/live/34020000001320000001.flv").kind, gb28181::HttpRouteKind::MethodNotAllowed);
    EXPECT_EQ(route_raw("PUT", "/api/streams").kind, gb28181::HttpRouteKind::MethodNotAllowed);
    EXPECT_EQ(route_raw("DELETE", "/").kind, gb28181::HttpRouteKind::MethodNotAllowed);
    EXPECT_EQ(route_raw("HEAD", "/").kind, gb28181::HttpRouteKind::MethodNotAllowed);

    // Path traversal & encoded traversal -> 400 Bad Request.
    const std::vector<std::string> traversal_paths = {
        "/../etc/passwd",
        "/live/../../etc/passwd.flv",
        "/live/..\\windows\\win.ini.flv",
        "/%2e%2e/etc/passwd",
        "/%2E%2E/secret",
        "/live/%2f34020000001320000001.flv",
        "/live/%5c34020000001320000001.flv",
        "/live/34020000001320000001%00.flv"
    };
    for (const auto& p : traversal_paths) {
        EXPECT_EQ(route_raw("GET", p).kind, gb28181::HttpRouteKind::BadRequest);
    }

    // Invalid DeviceID in /live/<id>.flv -> 400 Bad Request.
    const std::vector<std::string> bad_live_paths = {
        "/live/.flv",
        "/live/12345.flv",                      // too short
        "/live/340200000013200000019.flv",      // 21 digits
        "/live/3402000000132000000a.flv",       // non-digit
        "/live/34020000001320000001",           // missing .flv
        "/live/sub/34020000001320000001.flv"    // nested path
    };
    for (const auto& p : bad_live_paths) {
        EXPECT_EQ(route_raw("GET", p).kind, gb28181::HttpRouteKind::BadRequest);
    }
}

// Edge 4c + D4 headers: CORS, Cache-Control: no-cache, OPTIONS 204, 405 Allow, FLV chunked headers.
void TestResponseHeaders() {
    const std::string flv_hdr = gb28181::BuildFlvStreamResponseHeaders();
    EXPECT_TRUE(flv_hdr.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(flv_hdr.find("Content-Type: video/x-flv\r\n") != std::string::npos);
    EXPECT_TRUE(flv_hdr.find("Transfer-Encoding: chunked\r\n") != std::string::npos);
    EXPECT_TRUE(flv_hdr.find("Cache-Control: no-cache\r\n") != std::string::npos);
    EXPECT_TRUE(flv_hdr.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(flv_hdr.size() >= 4 && flv_hdr.substr(flv_hdr.size() - 4) == "\r\n\r\n");

    const std::string preflight = gb28181::BuildCorsPreflightResponse();
    EXPECT_TRUE(preflight.find("HTTP/1.1 204 No Content\r\n") == 0);
    EXPECT_TRUE(preflight.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(preflight.find("Access-Control-Allow-Methods: GET, OPTIONS\r\n") != std::string::npos);
    EXPECT_TRUE(preflight.find("Access-Control-Allow-Headers: *\r\n") != std::string::npos);
    EXPECT_TRUE(preflight.find("Cache-Control: no-cache\r\n") != std::string::npos);
    // RFC 9110 §8.6: 204 No Content MUST NOT include Content-Length.
    EXPECT_TRUE(preflight.find("Content-Length:") == std::string::npos);
    EXPECT_TRUE(preflight.size() >= 4 && preflight.substr(preflight.size() - 4) == "\r\n\r\n");

    const std::string flv_hdr_10 = gb28181::BuildFlvStreamResponseHeaders(false);
    EXPECT_TRUE(flv_hdr_10.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(flv_hdr_10.find("Transfer-Encoding:") == std::string::npos);

    const std::string err405 = gb28181::BuildHttpResponse(
        405, "Method Not Allowed", "text/plain", "Method Not Allowed\n", {{"Allow", "GET, OPTIONS"}});
    EXPECT_TRUE(err405.find("HTTP/1.1 405 Method Not Allowed\r\n") == 0);
    EXPECT_TRUE(err405.find("Allow: GET, OPTIONS\r\n") != std::string::npos);
    EXPECT_TRUE(err405.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(err405.find("Cache-Control: no-cache\r\n") != std::string::npos);
    EXPECT_TRUE(err405.find("Content-Length: 19\r\n") != std::string::npos);
    EXPECT_TRUE(err405.find("\r\n\r\nMethod Not Allowed\n") != std::string::npos);
}

// DeviceManager::ListDevices() sorted output + BuildStreamsJson schema & escaping.
void TestListDevicesAndStreamsJson() {
    gb28181::DeviceManagerConfig cfg;
    cfg.password = "";
    gb28181::DeviceManager dm(cfg);

    // Register out of order to verify deterministic ascending sort by device_id.
    EXPECT_EQ(dm.HandleRegister("34020000001320000002", "10.0.0.2", 5062, std::nullopt, 3600, 2000).status_code, 200);
    EXPECT_EQ(dm.HandleRegister("34020000001320000001", "10.0.0.1", 5061, std::nullopt, 3600, 1000).status_code, 200);

    const auto devices = dm.ListDevices();
    EXPECT_EQ(devices.size(), 2u);
    if (devices.size() == 2u) {
        EXPECT_EQ(devices[0].device_id, "34020000001320000001");
        EXPECT_EQ(devices[1].device_id, "34020000001320000002");
    }

    gb28181::StreamStatsSnapshot snap;
    snap.device_id = "34020000001320000001";
    snap.state = "Streaming";
    snap.rtp_port = 10000;
    snap.ssrc = 100000001u;
    snap.sinks = 2;
    snap.rtp_received = 120;
    snap.rtp_reordered = 3;
    snap.rtp_lost = 1;
    snap.frames = 45;

    const std::string json = gb28181::BuildStreamsJson(devices, {snap});
    const std::string expected =
        "{\"devices\":["
        "{\"device_id\":\"34020000001320000001\",\"peer\":\"10.0.0.1:5061\",\"last_seen_ms\":1000,\"channels\":[]},"
        "{\"device_id\":\"34020000001320000002\",\"peer\":\"10.0.0.2:5062\",\"last_seen_ms\":2000,\"channels\":[]}"
        "],\"streams\":["
        "{\"device_id\":\"34020000001320000001\",\"channel_id\":\"34020000001320000001\","
        "\"state\":\"Streaming\",\"transport\":\"udp\",\"video_codec\":\"unknown\",\"audio_codec\":\"none\","
        "\"rtp_port\":10000,"
        "\"ssrc\":100000001,\"sinks\":2,\"rtp_received\":120,\"rtp_reordered\":3,\"rtp_lost\":1,\"frames\":45}"
        "]}";
    EXPECT_EQ(json, expected);

    snap.transport = "tcp_passive";
    snap.channel_id = "34020000001310000001";
    snap.video_codec = "h265";
    snap.audio_codec = "pcma";
    const std::string json_tcp = gb28181::BuildStreamsJson(devices, {snap});
    EXPECT_TRUE(json_tcp.find("\"transport\":\"tcp_passive\"") != std::string::npos);
    EXPECT_TRUE(json_tcp.find("\"channel_id\":\"34020000001310000001\"") != std::string::npos);
    EXPECT_TRUE(json_tcp.find("\"video_codec\":\"h265\"") != std::string::npos);
    EXPECT_TRUE(json_tcp.find("\"audio_codec\":\"pcma\"") != std::string::npos);

    // JSON escaping check on quotes / backslashes + GB2312 invalid UTF-8 bytes & 0x7F -> \ufffd (valid RFC 8259 UTF-8).
    gb28181::DeviceSession tricky;
    tricky.device_id = "dev\"\\1";
    tricky.peer_ip = "127.0.0.1";
    tricky.peer_port = 5060;
    tricky.last_seen_ms = 1;
    // Valid UTF-8 "门" (E9 97 A8) + invalid GB2312 bytes (B4 F3) + DEL (7F)
    tricky.channels.push_back(gb28181::ChannelInfo{
        "34020000001310000001",
        std::string("\xE9\x97\xA8\xB4\xF3\x7F"),
        "ON"});
    const std::string escaped_json = gb28181::BuildStreamsJson({tricky}, {});
    EXPECT_TRUE(escaped_json.find("\"device_id\":\"dev\\\"\\\\1\"") != std::string::npos);
    EXPECT_TRUE(escaped_json.find("\"name\":\"\xE9\x97\xA8\\ufffd\\ufffd\\ufffd\"") != std::string::npos);
}

} // namespace

int main() {
    TestIncrementalHttpParsing();
    TestRoutingAndSecurityGuards();
    TestResponseHeaders();
    TestListDevicesAndStreamsJson();

    if (g_failures == 0) {
        std::printf("ALL test_http_codec PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_http_codec FAILED with %d failure(s)\n", g_failures);
    return 1;
}
