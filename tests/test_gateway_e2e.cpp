#include "app/gateway_app.h"
#include "gb_simulator.h"
#include "http_flv/flv_muxer.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using gb28181::EventLoop;
using gb28181::GatewayApp;
using gb28181::GatewayConfig;
using gb28181::GbSimulator;
using gb28181::GbSimulatorConfig;
using gb28181::ParseGatewayCliArgs;
using gb28181::ParseSimulatorCliArgs;

namespace {

int ConnectLoopbackTcp(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void SendAll(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            ::usleep(1000);
        } else {
            break;
        }
    }
}

bool DecodeChunkedBody(const std::string& raw, std::vector<uint8_t>& out) {
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string::npos) break;
        const std::string hex = raw.substr(pos, crlf - pos);
        if (hex.empty()) return false;
        size_t chunk_len = 0;
        for (char c : hex) {
            chunk_len <<= 4;
            if (c >= '0' && c <= '9') chunk_len |= static_cast<size_t>(c - '0');
            else if (c >= 'a' && c <= 'f') chunk_len |= static_cast<size_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') chunk_len |= static_cast<size_t>(c - 'A' + 10);
            else return false;
        }
        pos = crlf + 2;
        if (chunk_len == 0) break;
        if (pos + chunk_len + 2 > raw.size()) break;
        out.insert(out.end(),
                   reinterpret_cast<const uint8_t*>(raw.data() + pos),
                   reinterpret_cast<const uint8_t*>(raw.data() + pos + chunk_len));
        pos += chunk_len + 2;
    }
    return !out.empty();
}

// Builds deterministic MPEG-PS packs with IDR + P + B (PTS != DTS -> non-zero CTS) sized > 2KB each
// so each pack produces multiple RTP packets for reorder + 65535->0 wrap testing.
std::vector<std::vector<uint8_t>> BuildSyntheticPsPacks() {
    std::vector<std::vector<uint8_t>> packs;
    const std::vector<uint8_t> sps = {0x00, 0x00, 0x00, 0x01, 0x67, 0x4D, 0x40, 0x1F};
    const std::vector<uint8_t> pps = {0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80};

    for (int i = 0; i < 16; ++i) {
        std::vector<uint8_t> pack = gb28181_test::SpecC1PackHeader();
        const int64_t dts_90k = static_cast<int64_t>(i) * 3600 + 9000;
        int64_t pts_90k = dts_90k;
        std::vector<uint8_t> es;
        if (i % 4 == 0) {
            gb28181_test::AppendBytes(pack, gb28181_test::SpecC1SystemHeader());
            gb28181_test::AppendBytes(pack, gb28181_test::SpecC1Psm());
            gb28181_test::AppendBytes(es, sps);
            gb28181_test::AppendBytes(es, pps);
            // IDR slice (first_mb_in_slice = 0 -> byte 0x88)
            es.insert(es.end(), {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84});
            pts_90k = dts_90k + 3600; // CTS = +40ms
        } else if (i % 4 == 1) {
            // P-frame with positive CTS = +80ms
            es.insert(es.end(), {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x01});
            pts_90k = dts_90k + 7200;
        } else {
            // B-frame (PTS == DTS or shifted)
            es.insert(es.end(), {0x00, 0x00, 0x00, 0x01, 0x01, 0x9E, 0x02});
            pts_90k = dts_90k;
        }
        // Pad slice body to ~2800 bytes (> 2 RTP packets per pack)
        es.resize(es.size() + 2800, static_cast<uint8_t>(0x30 + (i & 0x0F)));
        gb28181_test::AppendBytes(pack, gb28181_test::BuildPes(0xE0, pts_90k, dts_90k, es));
        packs.push_back(std::move(pack));
    }
    return packs;
}

void TestCliParsing() {
    {
        char arg0[] = "gb28181_gateway";
        char* argv[] = {arg0};
        std::string cfg;
        bool help = true;
        std::string err;
        assert(ParseGatewayCliArgs(1, argv, cfg, help, err));
        assert(cfg == "gateway.toml");
        assert(!help);
    }
    {
        char arg0[] = "gb28181_gateway";
        char arg1[] = "-c";
        char arg2[] = "/tmp/custom.toml";
        char* argv[] = {arg0, arg1, arg2};
        std::string cfg;
        bool help = false;
        std::string err;
        assert(ParseGatewayCliArgs(3, argv, cfg, help, err));
        assert(cfg == "/tmp/custom.toml");
        assert(!help);
    }
    {
        char arg0[] = "gb28181_gateway";
        char arg1[] = "--config=/tmp/eq.toml";
        char* argv[] = {arg0, arg1};
        std::string cfg;
        bool help = false;
        std::string err;
        assert(ParseGatewayCliArgs(2, argv, cfg, help, err));
        assert(cfg == "/tmp/eq.toml");
    }
    {
        char arg0[] = "gb28181_gateway";
        char arg1[] = "--help";
        char* argv[] = {arg0, arg1};
        std::string cfg;
        bool help = false;
        std::string err;
        assert(ParseGatewayCliArgs(2, argv, cfg, help, err));
        assert(help);
    }
    {
        char arg0[] = "gb28181_gateway";
        char arg1[] = "--unknown";
        char* argv[] = {arg0, arg1};
        std::string cfg;
        bool help = false;
        std::string err;
        assert(!ParseGatewayCliArgs(2, argv, cfg, help, err));
        assert(!err.empty());
    }
    {
        char arg0[] = "gb_simulator";
        char arg1[] = "--server-port";
        char arg2[] = "15060";
        char arg3[] = "--start-seq";
        char arg4[] = "65520";
        char arg5[] = "--reorder";
        char arg6[] = "15";
        char arg7[] = "--seed";
        char arg8[] = "42";
        char arg9[] = "--no-rtp";
        char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8, arg9};
        GbSimulatorConfig scfg;
        bool help = false;
        std::string err;
        assert(ParseSimulatorCliArgs(10, argv, scfg, help, err));
        assert(!help);
        assert(scfg.server_port == 15060);
        assert(scfg.start_seq == 65520);
        assert(scfg.reorder_pct == 15);
        assert(scfg.seed == 42);
        assert(scfg.no_rtp);
    }
}

void TestBindFailureFastExit() {
    EventLoop loop;
    GatewayConfig cfg1;
    cfg1.sip_ip = "127.0.0.1";
    cfg1.sip_port = 0;
    cfg1.http_port = 0;
    cfg1.rtsp_port = 0;
    cfg1.public_ip = "127.0.0.1";
    cfg1.password = "12345678";
    cfg1.rtp_port_min = 18100;
    cfg1.rtp_port_max = 18110;

    GatewayApp app1(loop, cfg1);
    std::string err;
    assert(app1.Start(&err));
    assert(app1.sip_port() != 0);
    assert(app1.http_port() != 0);

    // Collide on SIP port
    GatewayConfig cfg_sip_dup = cfg1;
    cfg_sip_dup.sip_port = app1.sip_port();
    cfg_sip_dup.http_port = 0;
    GatewayApp app_sip_dup(loop, cfg_sip_dup);
    err.clear();
    assert(!app_sip_dup.Start(&err));
    assert(!err.empty());

    // Collide on HTTP port (must also clean up bound SIP socket)
    GatewayConfig cfg_http_dup = cfg1;
    cfg_http_dup.sip_port = 0;
    cfg_http_dup.http_port = app1.http_port();
    GatewayApp app_http_dup(loop, cfg_http_dup);
    err.clear();
    assert(!app_http_dup.Start(&err));
    assert(!err.empty());

    app1.Stop();
}

void TestFullLoopbackRegisterInviteFlvBye() {
    EventLoop loop;
    GatewayConfig gw_cfg;
    gw_cfg.sip_ip = "127.0.0.1";
    gw_cfg.sip_port = 0;
    gw_cfg.http_port = 0;
    gw_cfg.rtsp_port = 0;
    gw_cfg.public_ip = "127.0.0.1";
    gw_cfg.password = "12345678";
    gw_cfg.rtp_port_min = 18000;
    gw_cfg.rtp_port_max = 18020; // 11 even ports
    gw_cfg.invite_timeout_ms = 2000;
    gw_cfg.upstream_timeout_ms = 2000;
    gw_cfg.idle_timeout_ms = 250;

    GatewayApp app(loop, gw_cfg);
    std::string err;
    assert(app.Start(&err));
    const size_t initial_ports = app.available_rtp_ports();
    assert(initial_ports == 11);

    GbSimulatorConfig sim_cfg;
    sim_cfg.server_ip = "127.0.0.1";
    sim_cfg.server_port = app.sip_port();
    sim_cfg.device_id = "34020000001320000001";
    sim_cfg.realm = gw_cfg.sip_domain;
    sim_cfg.password = "12345678";
    sim_cfg.fps = 50;
    sim_cfg.start_seq = 65520;
    sim_cfg.reorder_pct = 15;
    sim_cfg.loss_pct = 0;
    sim_cfg.seed = 42;
    sim_cfg.keepalive_interval_ms = 120;

    GbSimulator sim(loop, sim_cfg);
    sim.SetPsPacks(BuildSyntheticPsPacks());
    assert(sim.Start(&err));

    int flv_fd = -1;
    int api_fd = -1;
    std::string flv_raw;
    std::string api_raw;
    bool flv_started = false;
    bool api_queried = false;
    bool flv_closed = false;
    bool all_done = false;

    const auto poll_timer = loop.RunEvery(20, [&]() {
        if (!flv_started && sim.stats().registered && sim.stats().keepalive_oks >= 1) {
            flv_started = true;
            flv_fd = ConnectLoopbackTcp(app.http_port());
            assert(flv_fd >= 0);
            SendAll(flv_fd,
                    "GET /live/34020000001320000001.flv HTTP/1.1\r\n"
                    "Host: 127.0.0.1\r\n"
                    "\r\n");
            loop.AddFd(flv_fd, EPOLLIN, [&](uint32_t) {
                char buf[8192];
                for (;;) {
                    ssize_t n = ::recv(flv_fd, buf, sizeof(buf), 0);
                    if (n > 0) flv_raw.append(buf, static_cast<size_t>(n));
                    else break;
                }
            });
        }

        if (flv_started && !api_queried && flv_raw.size() > 16000) {
            api_queried = true;
            api_fd = ConnectLoopbackTcp(app.http_port());
            assert(api_fd >= 0);
            SendAll(api_fd, "GET /api/streams HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            loop.AddFd(api_fd, EPOLLIN, [&](uint32_t) {
                char buf[4096];
                for (;;) {
                    ssize_t n = ::recv(api_fd, buf, sizeof(buf), 0);
                    if (n > 0) api_raw.append(buf, static_cast<size_t>(n));
                    else break;
                }
            });
        }

        if (api_queried && !flv_closed && api_raw.find("\"streams\":[") != std::string::npos &&
            api_raw.find("]}") != std::string::npos) {
            flv_closed = true;
            loop.DelFd(api_fd);
            ::close(api_fd);
            api_fd = -1;
            loop.DelFd(flv_fd);
            ::close(flv_fd);
            flv_fd = -1;
        }

        if (flv_closed && sim.stats().byes_received >= 1 &&
            app.active_stream_count() == 0 &&
            app.available_rtp_ports() == initial_ports) {
            all_done = true;
            loop.Quit();
        }
    });

    const auto guard_timer = loop.RunAfter(4000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll_timer);
    loop.CancelTimer(guard_timer);

    if (api_fd >= 0) {
        loop.DelFd(api_fd);
        ::close(api_fd);
    }
    if (flv_fd >= 0) {
        loop.DelFd(flv_fd);
        ::close(flv_fd);
    }

    assert(all_done);
    assert(sim.stats().auth_challenges >= 1);
    assert(sim.stats().registered_count >= 1);
    assert(sim.stats().keepalive_oks >= 1);
    assert(sim.stats().invites_received == 1);
    assert(sim.stats().acks_received == 1);
    assert(sim.stats().byes_received == 1);
    assert(sim.stats().rtp_packets_sent > 20);

    // Verify HTTP-FLV headers + FLV header (D1) + AVC Sequence Header + video tags with non-zero CTS
    const size_t hdr_end = flv_raw.find("\r\n\r\n");
    assert(hdr_end != std::string::npos);
    const std::string http_hdr = flv_raw.substr(0, hdr_end);
    assert(http_hdr.find("200 OK") != std::string::npos);
    assert(http_hdr.find("video/x-flv") != std::string::npos);
    assert(http_hdr.find("Transfer-Encoding: chunked") != std::string::npos);

    std::vector<uint8_t> flv_bytes;
    assert(DecodeChunkedBody(flv_raw.substr(hdr_end + 4), flv_bytes));
    assert(flv_bytes.size() > 64);
    const auto expected_flv_hdr = gb28181::BuildFlvHeader();
    assert(std::equal(expected_flv_hdr.begin(), expected_flv_hdr.end(), flv_bytes.begin()));

    // Walk FLV tags to verify seq header + video frames + at least one non-zero CTS
    size_t off = 13;
    bool saw_seq_hdr = false;
    bool saw_nonzero_cts = false;
    size_t video_tags = 0;
    while (off + 11 <= flv_bytes.size()) {
        const uint8_t tag_type = flv_bytes[off];
        const uint32_t data_size = (static_cast<uint32_t>(flv_bytes[off + 1]) << 16) |
                                   (static_cast<uint32_t>(flv_bytes[off + 2]) << 8) |
                                   flv_bytes[off + 3];
        if (off + 11 + data_size + 4 > flv_bytes.size()) break;
        if (tag_type == 9 && data_size >= 5) {
            const uint8_t avc_pkt_type = flv_bytes[off + 11 + 1];
            if (avc_pkt_type == 0) {
                saw_seq_hdr = true;
            } else if (avc_pkt_type == 1) {
                ++video_tags;
                const uint32_t cts = (static_cast<uint32_t>(flv_bytes[off + 11 + 2]) << 16) |
                                     (static_cast<uint32_t>(flv_bytes[off + 11 + 3]) << 8) |
                                     flv_bytes[off + 11 + 4];
                if (cts != 0) saw_nonzero_cts = true;
            }
        }
        off += 11 + data_size + 4;
    }
    assert(saw_seq_hdr);
    assert(video_tags >= 3);
    assert(saw_nonzero_cts);

    // Verify /api/streams snapshot observed active streaming with reordered packets
    assert(api_raw.find("34020000001320000001") != std::string::npos);
    assert(api_raw.find("\"state\":\"Streaming\"") != std::string::npos);
    assert(api_raw.find("\"rtp_reordered\":0,") == std::string::npos);

    sim.Stop();
    app.Stop();
}

void TestRtpPortCollisionSkipAndWrongPasswordNoStorm() {
    // 1. External UDP socket holding rtp_port_min (even with SO_REUSEADDR=1) must force
    //    RtpUdpReceiver::Start() to fail with EADDRINUSE so StreamManager skips to rtp_port_min + 2.
    int occupier_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    assert(occupier_fd >= 0);
    int reuse = 1;
    assert(::setsockopt(occupier_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    sockaddr_in occ_addr{};
    occ_addr.sin_family = AF_INET;
    occ_addr.sin_port = htons(18200);
    occ_addr.sin_addr.s_addr = INADDR_ANY;
    assert(::bind(occupier_fd, reinterpret_cast<const sockaddr*>(&occ_addr), sizeof(occ_addr)) == 0);

    EventLoop loop;
    GatewayConfig gw_cfg;
    gw_cfg.sip_ip = "127.0.0.1";
    gw_cfg.sip_port = 0;
    gw_cfg.http_port = 0;
    gw_cfg.rtsp_port = 0;
    gw_cfg.public_ip = "127.0.0.1";
    gw_cfg.password = "correct-pass";
    gw_cfg.rtp_port_min = 18200;
    gw_cfg.rtp_port_max = 18206;
    gw_cfg.invite_timeout_ms = 2000;
    gw_cfg.idle_timeout_ms = 200;

    GatewayApp app(loop, gw_cfg);
    std::string err;
    assert(app.Start(&err));

    // Wrong-password simulator must NOT enter an unbounded 401 retry storm.
    GbSimulatorConfig bad_sim_cfg;
    bad_sim_cfg.server_ip = "127.0.0.1";
    bad_sim_cfg.server_port = app.sip_port();
    bad_sim_cfg.device_id = "34020000001320000088";
    bad_sim_cfg.realm = gw_cfg.sip_domain;
    bad_sim_cfg.password = "wrong-pass";
    bad_sim_cfg.no_rtp = true;
    bad_sim_cfg.register_retry_ms = 2000;
    GbSimulator bad_sim(loop, bad_sim_cfg);
    assert(bad_sim.Start(&err));

    // Invalid server_ip must fail fast on Start().
    GbSimulatorConfig invalid_ip_cfg = bad_sim_cfg;
    invalid_ip_cfg.server_ip = "not-an-ip";
    GbSimulator invalid_sim(loop, invalid_ip_cfg);
    err.clear();
    assert(!invalid_sim.Start(&err));
    assert(!err.empty());

    // Valid simulator to verify StreamManager skips occupied port 18200 -> allocates 18202.
    GbSimulatorConfig ok_sim_cfg;
    ok_sim_cfg.server_ip = "127.0.0.1";
    ok_sim_cfg.server_port = app.sip_port();
    ok_sim_cfg.device_id = "34020000001320000002";
    ok_sim_cfg.realm = gw_cfg.sip_domain;
    ok_sim_cfg.password = "correct-pass";
    ok_sim_cfg.fps = 50;
    ok_sim_cfg.keepalive_interval_ms = 500;
    GbSimulator ok_sim(loop, ok_sim_cfg);
    ok_sim.SetPsPacks(BuildSyntheticPsPacks());
    assert(ok_sim.Start(&err));

    int flv_fd = -1;
    int api_fd = -1;
    std::string flv_raw;
    std::string api_raw;
    bool flv_started = false;
    bool api_queried = false;
    bool saw_skipped_port = false;

    const auto poll_tid = loop.RunEvery(20, [&]() {
        if (!flv_started && ok_sim.stats().registered) {
            flv_started = true;
            flv_fd = ConnectLoopbackTcp(app.http_port());
            assert(flv_fd >= 0);
            SendAll(flv_fd, "GET /live/34020000001320000002.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            loop.AddFd(flv_fd, EPOLLIN, [&](uint32_t) {
                char buf[4096];
                while (::recv(flv_fd, buf, sizeof(buf), 0) > 0) {
                    flv_raw.append(buf, 1);
                }
            });
        }
        if (flv_started && !api_queried && !flv_raw.empty()) {
            api_queried = true;
            api_fd = ConnectLoopbackTcp(app.http_port());
            assert(api_fd >= 0);
            SendAll(api_fd, "GET /api/streams HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            loop.AddFd(api_fd, EPOLLIN, [&](uint32_t) {
                char buf[4096];
                for (;;) {
                    ssize_t n = ::recv(api_fd, buf, sizeof(buf), 0);
                    if (n > 0) api_raw.append(buf, static_cast<size_t>(n));
                    else break;
                }
            });
        }
        if (api_queried && api_raw.find("\"rtp_port\":18202") != std::string::npos) {
            saw_skipped_port = true;
            loop.Quit();
        }
    });
    const auto guard_tid = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll_tid);
    loop.CancelTimer(guard_tid);

    if (api_fd >= 0) { loop.DelFd(api_fd); ::close(api_fd); }
    if (flv_fd >= 0) { loop.DelFd(flv_fd); ::close(flv_fd); }

    assert(saw_skipped_port);
    assert(!bad_sim.stats().registered);
    // Initial REGISTER -> 401 -> authed REGISTER -> 401 (stops immediately until next 2s retry tick)
    assert(bad_sim.stats().auth_challenges == 2);
    assert(bad_sim.stats().register_sent == 2);

    ok_sim.Stop();
    bad_sim.Stop();
    app.Stop();
    ::close(occupier_fd);
}

} // namespace

int main() {
    TestCliParsing();
    TestBindFailureFastExit();
    TestFullLoopbackRegisterInviteFlvBye();
    TestRtpPortCollisionSkipAndWrongPasswordNoStorm();
    std::cout << "test_gateway_e2e PASSED\n";
    return 0;
}
