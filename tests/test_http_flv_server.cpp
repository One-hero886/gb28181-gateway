#include "http_flv/flv_muxer.h"
#include "http_flv/http_server.h"
#include "media/stream_manager.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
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

constexpr const char* kDev1 = "34020000001320000001";
constexpr const char* kDevOffline = "34020000001320000099";

int CreateNonBlockingTcpClient(uint16_t port, int rcvbuf_bytes = 0) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (rcvbuf_bytes > 0) {
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_bytes, sizeof(rcvbuf_bytes));
    }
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

int CreateUdpSocket(uint16_t& out_port) {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return -1;
    }
    out_port = ntohs(addr.sin_port);
    return fd;
}

bool SendUdp(int fd, uint16_t dst_port, const uint8_t* data, size_t len) {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dst_port);
    ::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    return ::sendto(fd, data, len, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
           static_cast<ssize_t>(len);
}

bool SendUdpStr(int fd, uint16_t dst_port, const std::string& s) {
    return SendUdp(fd, dst_port, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

bool RecvUdpStr(int fd, std::string& out) {
    char buf[8192];
    ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, nullptr, nullptr);
    if (n <= 0) {
        return false;
    }
    out.assign(buf, static_cast<size_t>(n));
    return true;
}

void SendAllTcp(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            ::usleep(1000);
        } else {
            break;
        }
    }
}

bool DrainTcp(int fd, std::string& out, bool& eof) {
    char buf[8192];
    bool got_any = false;
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            got_any = true;
        } else if (n == 0) {
            eof = true;
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                eof = true;
            }
            break;
        }
    }
    return got_any;
}

std::string MakeRegisterRequest(const std::string& device_id,
                                uint16_t local_port,
                                uint16_t server_port,
                                uint32_t cseq = 1,
                                uint32_t expires = 3600) {
    return "REGISTER sip:34020000002000000001@127.0.0.1:" + std::to_string(server_port) + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(local_port) + ";rport;branch=z9hG4bKreg" +
           std::to_string(cseq) + "\r\n"
           "From: <sip:" + device_id + "@3402000000>;tag=cam" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + device_id + "@3402000000>\r\n"
           "Call-ID: reg-" + device_id + "-" + std::to_string(cseq) + "\r\n"
           "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
           "Contact: <sip:" + device_id + "@127.0.0.1:" + std::to_string(local_port) + ">\r\n"
           "Expires: " + std::to_string(expires) + "\r\n"
           "Content-Length: 0\r\n\r\n";
}

std::string Build200OkForInvite(const gb28181::SipMessage& inv, uint32_t ssrc, uint16_t cam_rtp_port) {
    const std::string sdp = gb28181::BuildGbInviteSdp(
        "34020000002000000001", kDev1, "127.0.0.1", cam_rtp_port, ssrc);
    return gb28181::BuildSipResponse(
        inv, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, sdp, "cam-to-tag-1");
}

std::vector<uint8_t> BuildRtpPacket(uint16_t seq,
                                    uint32_t ts_90k,
                                    uint32_t ssrc,
                                    const std::vector<uint8_t>& payload,
                                    bool marker = false) {
    std::vector<uint8_t> pkt;
    pkt.reserve(12 + payload.size());
    pkt.push_back(0x80u);
    pkt.push_back(static_cast<uint8_t>((marker ? 0x80u : 0x00u) | 96u));
    pkt.push_back(static_cast<uint8_t>((seq >> 8) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>(seq & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ts_90k >> 24) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ts_90k >> 16) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ts_90k >> 8) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>(ts_90k & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ssrc >> 24) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ssrc >> 16) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>((ssrc >> 8) & 0xFFu));
    pkt.push_back(static_cast<uint8_t>(ssrc & 0xFFu));
    pkt.insert(pkt.end(), payload.begin(), payload.end());
    return pkt;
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

void PumpCameraInviteAck(int cam_fd,
                         uint16_t cam_port,
                         uint16_t sip_port,
                         bool& sent_200,
                         bool& got_ack,
                         uint16_t& gw_rtp_port,
                         uint32_t& gw_ssrc,
                         gb28181::SipMessage* last_invite_out = nullptr) {
    std::string pkt;
    while (RecvUdpStr(cam_fd, pkt)) {
        gb28181::SipMessage msg;
        if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) {
            continue;
        }
        if (msg.method == "INVITE" && !sent_200) {
            gb28181::GbSdpInfo sdp;
            if (gb28181::ParseGbSdp(msg.body, sdp)) {
                gw_rtp_port = sdp.port;
                gw_ssrc = sdp.ssrc;
                if (last_invite_out != nullptr) {
                    *last_invite_out = msg;
                }
                SendUdpStr(cam_fd, sip_port, Build200OkForInvite(msg, gw_ssrc, cam_port));
                sent_200 = true;
            }
        } else if (msg.method == "ACK") {
            got_ack = true;
        }
    }
}

void SendPsFrameOverRtp(int udp_fd,
                        uint16_t dst_port,
                        uint32_t ssrc,
                        uint16_t& seq,
                        int64_t pts_ms,
                        int64_t dts_ms,
                        const std::vector<uint8_t>& annexb,
                        bool include_psm) {
    std::vector<uint8_t> ps;
    if (include_psm) {
        auto pack = gb28181_test::SpecC1PackHeader(0);
        auto psm = gb28181_test::SpecC1Psm();
        ps.insert(ps.end(), pack.begin(), pack.end());
        ps.insert(ps.end(), psm.begin(), psm.end());
    }
    const int64_t pts_90k = pts_ms * 90LL;
    const int64_t dts_90k = dts_ms * 90LL;
    std::vector<uint8_t> pes = (pts_90k == dts_90k)
                                   ? gb28181_test::BuildPes(0xE0, pts_90k, std::nullopt, annexb)
                                   : gb28181_test::BuildPes(0xE0, pts_90k, dts_90k, annexb);
    ps.insert(ps.end(), pes.begin(), pes.end());

    // Split into <= 1200B RTP packets so realistic MTU and large frames work cleanly.
    const size_t kMaxChunk = 1200;
    for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
        const size_t n = std::min(kMaxChunk, ps.size() - off);
        std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                   ps.begin() + static_cast<std::ptrdiff_t>(off + n));
        const bool is_last = (off + n == ps.size());
        auto rtp = BuildRtpPacket(seq++, static_cast<uint32_t>(dts_90k), ssrc, chunk, is_last);
        SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
    }
}

bool DecodeHttpChunkedBody(const std::string& raw,
                           std::string& headers_out,
                           std::vector<uint8_t>& body_out) {
    const size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) {
        return false;
    }
    headers_out = raw.substr(0, sep + 4);
    body_out.clear();
    size_t pos = sep + 4;
    while (pos < raw.size()) {
        const size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string::npos) {
            break;
        }
        const std::string hex_len = raw.substr(pos, crlf - pos);
        if (hex_len.empty()) {
            return false;
        }
        size_t chunk_len = 0;
        for (char c : hex_len) {
            chunk_len *= 16;
            if (c >= '0' && c <= '9') {
                chunk_len += static_cast<size_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                chunk_len += static_cast<size_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                chunk_len += static_cast<size_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        pos = crlf + 2;
        if (chunk_len == 0) {
            break;
        }
        if (pos + chunk_len + 2 > raw.size()) {
            break; // Incomplete trailing chunk
        }
        body_out.insert(body_out.end(),
                        reinterpret_cast<const uint8_t*>(raw.data() + pos),
                        reinterpret_cast<const uint8_t*>(raw.data() + pos + chunk_len));
        if (raw[pos + chunk_len] != '\r' || raw[pos + chunk_len + 1] != '\n') {
            return false;
        }
        pos += chunk_len + 2;
    }
    return true;
}

struct ParsedFlvTag {
    uint8_t tag_type{0};
    uint32_t data_size{0};
    uint32_t dts_ms{0};
    uint8_t frame_type{0};
    uint8_t codec_id{0};
    uint8_t avc_pkt_type{0};
    int32_t cts_ms{0};
    std::vector<uint8_t> data;
};

bool ParseFlvStream(const std::vector<uint8_t>& flv,
                    std::vector<uint8_t>& header_out,
                    std::vector<ParsedFlvTag>& tags_out) {
    if (flv.size() < 13) {
        return false;
    }
    header_out.assign(flv.begin(), flv.begin() + 13);
    tags_out.clear();
    size_t pos = 13;
    while (pos + 11 <= flv.size()) {
        ParsedFlvTag t;
        t.tag_type = flv[pos];
        t.data_size = (static_cast<uint32_t>(flv[pos + 1]) << 16) |
                      (static_cast<uint32_t>(flv[pos + 2]) << 8) |
                      static_cast<uint32_t>(flv[pos + 3]);
        t.dts_ms = (static_cast<uint32_t>(flv[pos + 7]) << 24) |
                   (static_cast<uint32_t>(flv[pos + 4]) << 16) |
                   (static_cast<uint32_t>(flv[pos + 5]) << 8) |
                   static_cast<uint32_t>(flv[pos + 6]);
        if (pos + 11 + t.data_size + 4 > flv.size()) {
            break;
        }
        t.data.assign(flv.begin() + static_cast<std::ptrdiff_t>(pos + 11),
                      flv.begin() + static_cast<std::ptrdiff_t>(pos + 11 + t.data_size));
        if (t.tag_type == 9 && t.data.size() >= 5) {
            t.frame_type = (t.data[0] >> 4) & 0x0Fu;
            t.codec_id = t.data[0] & 0x0Fu;
            t.avc_pkt_type = t.data[1];
            uint32_t ucts = (static_cast<uint32_t>(t.data[2]) << 16) |
                            (static_cast<uint32_t>(t.data[3]) << 8) |
                            static_cast<uint32_t>(t.data[4]);
            if (ucts & 0x800000u) {
                ucts |= 0xFF000000u;
            }
            t.cts_ms = static_cast<int32_t>(ucts);
        }
        const uint32_t prev_sz =
            (static_cast<uint32_t>(flv[pos + 11 + t.data_size]) << 24) |
            (static_cast<uint32_t>(flv[pos + 11 + t.data_size + 1]) << 16) |
            (static_cast<uint32_t>(flv[pos + 11 + t.data_size + 2]) << 8) |
            static_cast<uint32_t>(flv[pos + 11 + t.data_size + 3]);
        if (prev_sz != 11u + t.data_size) {
            return false;
        }
        tags_out.push_back(std::move(t));
        pos += 11 + t.data_size + 4;
    }
    return true;
}

struct TestGateway {
    gb28181::EventLoop loop;
    gb28181::PortPool port_pool;
    std::unique_ptr<gb28181::SipServer> sip;
    std::unique_ptr<gb28181::StreamManager> sm;
    std::unique_ptr<gb28181::HttpServer> http;

    TestGateway(uint64_t invite_timeout_ms = 500,
                size_t slow_max_bytes = 4 * 1024 * 1024,
                size_t write_budget = 256 * 1024,
                uint64_t req_hdr_timeout_ms = 10000,
                std::string public_ip = "127.0.0.1",
                uint16_t rtsp_port = 8554,
                std::string index_html_path = "web/index.html")
        : port_pool(15000, 15040) {
        gb28181::SipServerConfig scfg;
        scfg.bind_ip = "127.0.0.1";
        scfg.bind_port = 0;
        scfg.public_ip = "127.0.0.1";
        scfg.password = "";
        scfg.invite_t1_ms = 100;
        sip = std::make_unique<gb28181::SipServer>(loop, scfg);
        EXPECT_TRUE(sip->Start());

        gb28181::StreamManagerConfig mcfg;
        mcfg.invite_timeout_ms = invite_timeout_ms;
        mcfg.upstream_timeout_ms = 1000;
        mcfg.idle_timeout_ms = 300;
        sm = std::make_unique<gb28181::StreamManager>(loop, *sip, port_pool, mcfg);

        gb28181::HttpServerConfig hcfg;
        hcfg.bind_ip = "127.0.0.1";
        hcfg.bind_port = 0;
        hcfg.public_ip = std::move(public_ip);
        hcfg.rtsp_port = rtsp_port;
        hcfg.slow_client_max_bytes = slow_max_bytes;
        hcfg.max_write_bytes_per_tick = write_budget;
        hcfg.request_header_timeout_ms = req_hdr_timeout_ms;
        hcfg.index_html_path = std::move(index_html_path);
        http = std::make_unique<gb28181::HttpServer>(loop, *sm, sip->device_manager(), hcfg);
        EXPECT_TRUE(http->Start());
    }

    ~TestGateway() {
        http->Stop();
        sm.reset();
        sip->Stop();
    }

    void RegisterCamera(int cam_fd, uint16_t cam_port, const std::string& dev_id) {
        SendUdpStr(cam_fd, sip->local_port(), MakeRegisterRequest(dev_id, cam_port, sip->local_port()));
        std::string resp;
        bool got_200 = false;
        auto tid = loop.RunEvery(5, [&]() {
            if (RecvUdpStr(cam_fd, resp) && resp.find("200 OK") != std::string::npos) {
                got_200 = true;
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);
        EXPECT_TRUE(got_200);
    }
};

// 1. Edge 4 over TCP + Slowloris header timeout + GET /api/streams + GET /
void TestHttpProtocolSecurityAndSlowloris() {
    TestGateway gw(500, 4 * 1024 * 1024, 256 * 1024, 150 /*header timeout 150ms*/);
    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    gw.RegisterCamera(cam_fd, cam_port, kDev1);

    auto run_single_request = [&](const std::vector<std::string>& chunks, uint64_t chunk_delay_ms) {
        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        EXPECT_TRUE(fd >= 0);
        std::string resp;
        bool eof = false;
        size_t idx = 0;
        gb28181::TimerId send_tid = 0;
        if (!chunks.empty()) {
            SendAllTcp(fd, chunks[0]);
            idx = 1;
        }
        if (chunks.size() > 1) {
            send_tid = gw.loop.RunEvery(chunk_delay_ms, [&]() {
                if (idx < chunks.size()) {
                    SendAllTcp(fd, chunks[idx++]);
                }
            });
        }
        auto poll_tid = gw.loop.RunEvery(5, [&]() {
            DrainTcp(fd, resp, eof);
            if (eof) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(1000, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        if (send_tid != 0) {
            gw.loop.CancelTimer(send_tid);
        }
        gw.loop.CancelTimer(poll_tid);
        gw.loop.CancelTimer(guard);
        ::close(fd);
        return resp;
    };

    // Split/partial HTTP request across 3 TCP fragments -> 200 OK JSON.
    const std::string api_resp = run_single_request(
        {"GET /api/", "streams HTTP/1.1\r\nHost: 127.0.0.1\r\n", "\r\n"}, 15);
    EXPECT_TRUE(api_resp.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(api_resp.find("Content-Type: application/json\r\n") != std::string::npos);
    EXPECT_TRUE(api_resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(api_resp.find("Cache-Control: no-cache\r\n") != std::string::npos);
    EXPECT_TRUE(api_resp.find(kDev1) != std::string::npos);

    // OPTIONS preflight -> 204 No Content with CORS headers.
    const std::string opt_resp = run_single_request(
        {"OPTIONS /live/34020000001320000001.flv HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 0);
    EXPECT_TRUE(opt_resp.find("HTTP/1.1 204 No Content\r\n") == 0);
    EXPECT_TRUE(opt_resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(opt_resp.find("Access-Control-Allow-Methods: GET, OPTIONS\r\n") != std::string::npos);
    EXPECT_TRUE(opt_resp.find("Cache-Control: no-cache\r\n") != std::string::npos);

    // Non-GET/OPTIONS -> 405 Method Not Allowed.
    const std::string post_resp = run_single_request(
        {"POST /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 0);
    EXPECT_TRUE(post_resp.find("HTTP/1.1 405 Method Not Allowed\r\n") == 0);
    EXPECT_TRUE(post_resp.find("Allow: GET, OPTIONS\r\n") != std::string::npos);
    EXPECT_TRUE(post_resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(post_resp.find("Cache-Control: no-cache\r\n") != std::string::npos);

    // Path traversal & invalid DeviceID -> 400 Bad Request.
    const std::string trav_resp = run_single_request(
        {"GET /../etc/passwd HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 0);
    EXPECT_TRUE(trav_resp.find("HTTP/1.1 400 Bad Request\r\n") == 0);
    EXPECT_TRUE(trav_resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);

    const std::string bad_id_resp = run_single_request(
        {"GET /live/not20digits.flv HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 0);
    EXPECT_TRUE(bad_id_resp.find("HTTP/1.1 400 Bad Request\r\n") == 0);

    // GET / -> 200 OK HTML containing flv.js preview page.
    const std::string idx_resp = run_single_request(
        {"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 0);
    EXPECT_TRUE(idx_resp.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(idx_resp.find("Content-Type: text/html") != std::string::npos);
    EXPECT_TRUE(idx_resp.find("flv.js") != std::string::npos);

    // Slowloris idle header timeout: partial request never finishes -> server closes after ~150ms.
    int slow_hdr_fd = CreateNonBlockingTcpClient(gw.http->local_port());
    EXPECT_TRUE(slow_hdr_fd >= 0);
    SendAllTcp(slow_hdr_fd, "GET /api/");
    std::string slow_hdr_resp;
    bool slow_hdr_eof = false;
    auto slow_poll = gw.loop.RunEvery(10, [&]() {
        DrainTcp(slow_hdr_fd, slow_hdr_resp, slow_hdr_eof);
        if (slow_hdr_eof) {
            gw.loop.Quit();
        }
    });
    auto slow_guard = gw.loop.RunAfter(800, [&]() { gw.loop.Quit(); });
    gw.loop.Run();
    gw.loop.CancelTimer(slow_poll);
    gw.loop.CancelTimer(slow_guard);
    ::close(slow_hdr_fd);

    EXPECT_TRUE(slow_hdr_eof);
    EXPECT_EQ(gw.http->header_timeout_disconnects(), 1u);
    EXPECT_EQ(gw.http->active_connection_count(), 0u);

    // Half-closed TCP client (shutdown(SHUT_WR) right after request) must still receive full 200 OK JSON.
    {
        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        EXPECT_TRUE(fd >= 0);
        SendAllTcp(fd, "GET /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n");
        ::shutdown(fd, SHUT_WR);
        std::string resp;
        bool eof = false;
        auto poll = gw.loop.RunEvery(5, [&]() {
            DrainTcp(fd, resp, eof);
            if (eof) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(800, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd);
        EXPECT_TRUE(resp.find("HTTP/1.1 200 OK\r\n") == 0);
        EXPECT_TRUE(resp.find(kDev1) != std::string::npos);
    }

    // Oversized header -> 431, malformed request -> 400.
    const std::string huge_resp = run_single_request(
        {"GET / HTTP/1.1\r\nX-Big: " + std::string(9000, 'x') + "\r\n\r\n"}, 0);
    EXPECT_TRUE(huge_resp.find("HTTP/1.1 431 ") == 0);

    const std::string malformed_resp = run_single_request({"GARBAGE\r\n\r\n"}, 0);
    EXPECT_TRUE(malformed_resp.find("HTTP/1.1 400 Bad Request\r\n") == 0);

    ::close(cam_fd);
}

// 2. Edge 5 + offline 404 + cold-start 504 (Pending exempt from header timeout) + Pending viewer disconnect -> CANCEL
void TestPendingTimeoutAndDisconnectCancel() {
    // header timeout = 120ms, invite timeout = 350ms -> verifies Pending wait is NOT killed by header timeout!
    TestGateway gw(350 /*invite_timeout_ms*/, 4 * 1024 * 1024, 256 * 1024, 120 /*header_timeout_ms*/);
    const size_t initial_free_ports = gw.port_pool.FreeCount();

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    gw.RegisterCamera(cam_fd, cam_port, kDev1);

    // Offline device -> immediate 404.
    {
        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        SendAllTcp(fd, std::string("GET /live/") + kDevOffline + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        std::string resp;
        bool eof = false;
        auto poll = gw.loop.RunEvery(5, [&]() {
            DrainTcp(fd, resp, eof);
            if (eof) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(500, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd);
        EXPECT_TRUE(resp.find("HTTP/1.1 404 Not Found\r\n") == 0);
        EXPECT_TRUE(resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
        EXPECT_TRUE(resp.find("Cache-Control: no-cache\r\n") != std::string::npos);
    }

    // Cold-start Pending timeout (350ms > header_timeout 120ms): must NOT be cut at 120ms, must get 504 at 350ms.
    {
        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        std::string resp;
        bool eof = false;
        bool alive_after_200ms = false;
        auto mid_chk = gw.loop.RunAfter(200, [&]() {
            DrainTcp(fd, resp, eof);
            alive_after_200ms = (!eof && resp.empty());
        });
        auto poll = gw.loop.RunEvery(10, [&]() {
            DrainTcp(fd, resp, eof);
            if (eof) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(1200, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(mid_chk);
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd);

        EXPECT_TRUE(alive_after_200ms);
        EXPECT_EQ(gw.http->header_timeout_disconnects(), 0u);
        EXPECT_TRUE(resp.find("HTTP/1.1 504 Gateway Timeout\r\n") == 0);
        EXPECT_TRUE(resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
        EXPECT_EQ(gw.sm->ActiveStreamCount(), 0u);
        EXPECT_EQ(gw.port_pool.FreeCount(), initial_free_ports);
    }

    // Drain any old INVITE/CANCEL packets from camera UDP socket.
    {
        std::string junk;
        while (RecvUdpStr(cam_fd, junk)) {}
    }

    // Edge 5: Two viewers enter Pending, viewer 1 disconnects (still 1 viewer -> no CANCEL),
    // then viewer 2 disconnects (last viewer -> immediate CANCEL + port reclaim).
    {
        int fd1 = CreateNonBlockingTcpClient(gw.http->local_port());
        int fd2 = CreateNonBlockingTcpClient(gw.http->local_port());
        const std::string req = std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n";
        SendAllTcp(fd1, req);

        std::string invite_raw;
        std::string cancel_raw;
        bool sent_fd2 = false;
        bool closed_fd1 = false;
        bool closed_fd2 = false;
        bool stream_kept_after_fd1 = false;

        auto poll = gw.loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                if (pkt.find("INVITE ") == 0 && invite_raw.empty()) {
                    invite_raw = pkt;
                } else if (pkt.find("CANCEL ") == 0) {
                    cancel_raw = pkt;
                    gw.loop.Quit();
                }
            }
            if (!invite_raw.empty() && !sent_fd2) {
                SendAllTcp(fd2, req);
                sent_fd2 = true;
            }
            if (sent_fd2 && !closed_fd1 && gw.sm->ActiveStreamCount() == 1) {
                auto st = gw.sm->FindStreamStats(kDev1);
                if (st.has_value() && st->sinks == 2) {
                    ::close(fd1);
                    fd1 = -1;
                    closed_fd1 = true;
                }
            } else if (closed_fd1 && !closed_fd2) {
                auto st = gw.sm->FindStreamStats(kDev1);
                if (st.has_value() && st->sinks == 1) {
                    stream_kept_after_fd1 = true;
                    ::close(fd2);
                    fd2 = -1;
                    closed_fd2 = true;
                }
            }
        });
        auto guard = gw.loop.RunAfter(1500, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        if (fd1 >= 0) ::close(fd1);
        if (fd2 >= 0) ::close(fd2);

        EXPECT_TRUE(!invite_raw.empty());
        EXPECT_TRUE(stream_kept_after_fd1);
        EXPECT_TRUE(!cancel_raw.empty());
        EXPECT_EQ(gw.sm->ActiveStreamCount(), 0u);
        EXPECT_EQ(gw.port_pool.FreeCount(), initial_free_ports);
    }

    ::close(cam_fd);
}

// 3. Cold-start live FLV + mid-stream 1-GOP second viewer (0-based per-sink ts) + mid-stream SPS/PPS update + /api/streams
void TestLiveFlvColdStartMidJoinAndSpsPpsChange() {
    TestGateway gw(1000);
    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    gw.RegisterCamera(cam_fd, cam_port, kDev1);

    const std::vector<uint8_t> sps1 = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps1 = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr1 = {0x65, 0x88, 0x84, 0x01, 0x02};
    const std::vector<uint8_t> p1 = {0x41, 0x9A, 0x01, 0x02};

    const std::vector<uint8_t> sps2 = {0x67, 0x64, 0x00, 0x28, 0xAC};
    const std::vector<uint8_t> pps2 = {0x68, 0xEE, 0x3C, 0xB0};
    const std::vector<uint8_t> idr2 = {0x65, 0x88, 0x99, 0xAA};
    const std::vector<uint8_t> p2 = {0x41, 0x9A, 0xBB, 0xCC};

    int fd_a = CreateNonBlockingTcpClient(gw.http->local_port());
    int fd_b = -1;
    int fd_api = -1;
    const std::string flv_req = std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n";
    SendAllTcp(fd_a, flv_req);

    std::string raw_a;
    std::string raw_b;
    std::string raw_api;
    bool eof_a = false;
    bool eof_b = false;
    bool eof_api = false;

    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 100;
    bool sent_200 = false;
    bool got_ack = false;
    bool pushed_gop1 = false;
    bool joined_b = false;
    bool pushed_sps2 = false;
    bool requested_api = false;

    auto poll = gw.loop.RunEvery(10, [&]() {
        PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);

        if (got_ack && !pushed_gop1) {
            // Frame 1: SPS1+PPS1+IDR1 (pts=1080, dts=1000 -> cts=80)
            // Frame 2: P1 (pts=1040, dts=1040)
            // Frame 3: P1' (pts=1080, dts=1080) to flush Frame 2 out of streaming PsDemuxer
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1000,
                               MakeAnnexB({sps1, pps1, idr1}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({p1}), false);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1080,
                               MakeAnnexB({p1}), false);
            pushed_gop1 = true;
        }

        DrainTcp(fd_a, raw_a, eof_a);
        if (fd_b >= 0) {
            DrainTcp(fd_b, raw_b, eof_b);
        }
        if (fd_api >= 0) {
            DrainTcp(fd_api, raw_api, eof_api);
        }

        // Once viewer A has received header + seq1 + IDR1 + P1, join viewer B mid-stream.
        if (pushed_gop1 && !joined_b) {
            std::string h;
            std::vector<uint8_t> flv;
            std::vector<uint8_t> flv_hdr;
            std::vector<ParsedFlvTag> tags;
            if (DecodeHttpChunkedBody(raw_a, h, flv) && ParseFlvStream(flv, flv_hdr, tags) && tags.size() >= 3) {
                fd_b = CreateNonBlockingTcpClient(gw.http->local_port());
                SendAllTcp(fd_b, flv_req);
                joined_b = true;
            }
        }

        // Once viewer B has received its 1-GOP fast-start tags, query /api/streams and push mid-stream SPS2/PPS2.
        if (joined_b && !pushed_sps2) {
            std::string h;
            std::vector<uint8_t> flv;
            std::vector<uint8_t> flv_hdr;
            std::vector<ParsedFlvTag> tags;
            if (DecodeHttpChunkedBody(raw_b, h, flv) && ParseFlvStream(flv, flv_hdr, tags) && tags.size() >= 3) {
                if (!requested_api) {
                    fd_api = CreateNonBlockingTcpClient(gw.http->local_port());
                    SendAllTcp(fd_api, "GET /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n");
                    requested_api = true;
                }
                // Frame 4: mid-stream SPS2+PPS2+IDR2 at dts=5000, pts=5040
                // Frame 5: P2 at dts=5040, pts=5040 (flushes IDR2)
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 5040, 5000,
                                   MakeAnnexB({sps2, pps2, idr2}), true);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 5040, 5040,
                                   MakeAnnexB({p2}), false);
                pushed_sps2 = true;
            }
        }

        if (pushed_sps2 && eof_api) {
            std::string ha, hb;
            std::vector<uint8_t> flv_a, flv_b, hdr_a, hdr_b;
            std::vector<ParsedFlvTag> tags_a, tags_b;
            if (DecodeHttpChunkedBody(raw_a, ha, flv_a) && ParseFlvStream(flv_a, hdr_a, tags_a) &&
                DecodeHttpChunkedBody(raw_b, hb, flv_b) && ParseFlvStream(flv_b, hdr_b, tags_b) &&
                tags_a.size() >= 6 && tags_b.size() >= 6) {
                gw.loop.Quit();
            }
        }
    });
    auto guard = gw.loop.RunAfter(2000, [&]() { gw.loop.Quit(); });
    gw.loop.Run();
    gw.loop.CancelTimer(poll);
    gw.loop.CancelTimer(guard);

    if (fd_a >= 0) ::close(fd_a);
    if (fd_b >= 0) ::close(fd_b);
    if (fd_api >= 0) ::close(fd_api);
    ::close(cam_fd);

    // Verify viewer A FLV tags.
    std::string hdr_str_a;
    std::vector<uint8_t> flv_a, flv_hdr_a;
    std::vector<ParsedFlvTag> tags_a;
    EXPECT_TRUE(DecodeHttpChunkedBody(raw_a, hdr_str_a, flv_a));
    EXPECT_TRUE(hdr_str_a.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(hdr_str_a.find("Content-Type: video/x-flv\r\n") != std::string::npos);
    EXPECT_TRUE(hdr_str_a.find("Transfer-Encoding: chunked\r\n") != std::string::npos);
    EXPECT_TRUE(hdr_str_a.find("Cache-Control: no-cache\r\n") != std::string::npos);
    EXPECT_TRUE(hdr_str_a.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
    EXPECT_TRUE(ParseFlvStream(flv_a, flv_hdr_a, tags_a));
    EXPECT_TRUE(flv_hdr_a == gb28181::BuildFlvHeader());

    // Expected tag sequence on A:
    // [0] SeqHeader(SPS1/PPS1, dts=0)
    // [1] IDR1 (dts=0, cts=80)
    // [2] P1   (dts=40, cts=0)
    // [3] P1'  (dts=80, cts=0)
    // [4] SeqHeader(SPS2/PPS2, dts=80)  <-- mid-stream SPS/PPS update!
    // [5] IDR2 (dts=4000, cts=40)
    EXPECT_TRUE(tags_a.size() >= 6u);
    if (tags_a.size() >= 6u) {
        EXPECT_EQ(tags_a[0].avc_pkt_type, 0u);
        EXPECT_EQ(tags_a[0].dts_ms, 0u);
        EXPECT_EQ(tags_a[0].data[6], 0x42u); // SPS1 profile

        EXPECT_EQ(tags_a[1].avc_pkt_type, 1u);
        EXPECT_EQ(tags_a[1].frame_type, 1u);
        EXPECT_EQ(tags_a[1].dts_ms, 0u);
        EXPECT_EQ(tags_a[1].cts_ms, 80);

        EXPECT_EQ(tags_a[2].avc_pkt_type, 1u);
        EXPECT_EQ(tags_a[2].frame_type, 2u);
        EXPECT_EQ(tags_a[2].dts_ms, 40u);
        EXPECT_EQ(tags_a[2].cts_ms, 0);

        // Locate the second AVC sequence header emitted for SPS2/PPS2.
        size_t seq2_idx = 0;
        for (size_t i = 1; i < tags_a.size(); ++i) {
            if (tags_a[i].avc_pkt_type == 0u) {
                seq2_idx = i;
                break;
            }
        }
        EXPECT_TRUE(seq2_idx >= 3u && seq2_idx + 1 < tags_a.size());
        if (seq2_idx >= 3u && seq2_idx + 1 < tags_a.size()) {
            EXPECT_EQ(tags_a[seq2_idx].data[6], 0x64u); // SPS2 profile
            EXPECT_EQ(tags_a[seq2_idx].dts_ms, tags_a[seq2_idx - 1].dts_ms); // monotonic, not reset to 0
            EXPECT_EQ(tags_a[seq2_idx + 1].frame_type, 1u);
            EXPECT_EQ(tags_a[seq2_idx + 1].dts_ms, 4000u);
            EXPECT_EQ(tags_a[seq2_idx + 1].cts_ms, 40);
        }
    }

    // Verify viewer B (mid-stream joiner) also got 1-GOP starting at dts=0 + mid-stream SPS2 SeqHeader.
    std::string hdr_str_b;
    std::vector<uint8_t> flv_b, flv_hdr_b;
    std::vector<ParsedFlvTag> tags_b;
    EXPECT_TRUE(DecodeHttpChunkedBody(raw_b, hdr_str_b, flv_b));
    EXPECT_TRUE(ParseFlvStream(flv_b, flv_hdr_b, tags_b));
    EXPECT_TRUE(flv_hdr_b == gb28181::BuildFlvHeader());
    EXPECT_TRUE(tags_b.size() >= 6u);
    if (tags_b.size() >= 6u) {
        EXPECT_EQ(tags_b[0].avc_pkt_type, 0u);
        EXPECT_EQ(tags_b[1].frame_type, 1u);
        EXPECT_EQ(tags_b[1].dts_ms, 0u);
        EXPECT_EQ(tags_b[1].cts_ms, 80);
        bool saw_sps2_on_b = false;
        for (size_t i = 1; i < tags_b.size(); ++i) {
            if (tags_b[i].avc_pkt_type == 0u && tags_b[i].data.size() > 6 && tags_b[i].data[6] == 0x64u) {
                saw_sps2_on_b = true;
            }
        }
        EXPECT_TRUE(saw_sps2_on_b);
    }

    // Verify /api/streams returned active stream metrics.
    EXPECT_TRUE(raw_api.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(raw_api.find("\"state\":\"Streaming\"") != std::string::npos);
    EXPECT_TRUE(raw_api.find("\"sinks\":2") != std::string::npos);
    EXPECT_TRUE(raw_api.find("\"rtp_received\":") != std::string::npos);
}

// 4. Edge 3: Slow client exceeding buffer cap disconnects ONLY itself; healthy sibling gets 0 frame loss
//    even under small per-tick write budget without starving reactor timers.
void TestSlowClientBackpressureAndWriteBudget() {
    // Buffer cap (32KB) >> per-tick push (6KB), tight per-tick write budget (4KB < 6KB frame) exercises budgeting
    // while ensuring healthy sibling always drains well ahead of the 5ms push cadence even under VM jitter.
    TestGateway gw(1000, 32768 /*slow_client_max_bytes*/, 4096 /*max_write_bytes_per_tick*/, 5000);
    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    gw.RegisterCamera(cam_fd, cam_port, kDev1);

    // Slow client with tiny socket receive buffer and never calls recv().
    int fd_fast = CreateNonBlockingTcpClient(gw.http->local_port());
    int fd_slow = CreateNonBlockingTcpClient(gw.http->local_port(), 4096);
    EXPECT_TRUE(fd_fast >= 0 && fd_slow >= 0);

    const std::string req = std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n";
    SendAllTcp(fd_fast, req);
    SendAllTcp(fd_slow, req);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    std::vector<uint8_t> big_idr(6000, 0xAAu);
    big_idr[0] = 0x65u;
    big_idr[1] = 0x88u;
    std::vector<uint8_t> big_p(6000, 0x55u);
    big_p[0] = 0x41u;
    big_p[1] = 0x9Au;

    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;
    bool sent_200 = false;
    bool got_ack = false;
    int frames_sent = 0;
    int target_frames = 0; // Set to frames_sent + 10 once slow client disconnects.
    constexpr int kMaxFrames = 1500;
    std::string raw_fast;
    bool eof_fast = false;
    int timer_ticks = 0;

    // Healthy client drains continuously via epoll so it never backpressures its own socket.
    EXPECT_TRUE(gw.loop.AddFd(fd_fast, EPOLLIN, [&](uint32_t) {
        DrainTcp(fd_fast, raw_fast, eof_fast);
    }));

    auto heartbeat_tid = gw.loop.RunEvery(15, [&]() { ++timer_ticks; });

    auto push_tid = gw.loop.RunEvery(5, [&]() {
        PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);

        if (target_frames == 0 && gw.http->slow_client_disconnects() >= 1 && frames_sent >= 10) {
            // Keep pushing 10 more frames after slow client drops to prove fast client stays healthy.
            target_frames = std::min(kMaxFrames, frames_sent + 10);
        }

        const int limit = (target_frames > 0) ? target_frames : kMaxFrames;
        auto st = gw.sm->FindStreamStats(kDev1);
        if (got_ack && st.has_value() && (st->sinks == 2 || frames_sent > 0) && frames_sent < limit) {
            const int64_t ts = 1000LL + static_cast<int64_t>(frames_sent) * 40LL;
            if (frames_sent == 0) {
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ts, ts,
                                   MakeAnnexB({sps, pps, big_idr}), true);
            } else {
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ts, ts,
                                   MakeAnnexB({big_p}), false);
            }
            ++frames_sent;
        }

        DrainTcp(fd_fast, raw_fast, eof_fast);

        if (target_frames > 0 && frames_sent == target_frames) {
            std::string h;
            std::vector<uint8_t> flv, flv_hdr;
            std::vector<ParsedFlvTag> tags;
            if (DecodeHttpChunkedBody(raw_fast, h, flv) && ParseFlvStream(flv, flv_hdr, tags) &&
                tags.size() >= static_cast<size_t>(target_frames)) {
                gw.loop.Quit();
            }
        }
    });
    auto guard = gw.loop.RunAfter(5000, [&]() { gw.loop.Quit(); });
    gw.loop.Run();
    gw.loop.CancelTimer(heartbeat_tid);
    gw.loop.CancelTimer(push_tid);
    gw.loop.CancelTimer(guard);
    gw.loop.DelFd(fd_fast);

    EXPECT_TRUE(!eof_fast);
    EXPECT_EQ(gw.http->slow_client_disconnects(), 1u);
    EXPECT_TRUE(target_frames > 0);
    auto st = gw.sm->FindStreamStats(kDev1);
    EXPECT_TRUE(st.has_value());
    if (st.has_value()) {
        EXPECT_EQ(st->sinks, 1u); // Only fast client remains.
    }
    EXPECT_TRUE(timer_ticks >= 5); // EventLoop remained responsive under tight write budget.

    std::string h_fast;
    std::vector<uint8_t> flv_fast, flv_hdr_fast;
    std::vector<ParsedFlvTag> tags_fast;
    EXPECT_TRUE(DecodeHttpChunkedBody(raw_fast, h_fast, flv_fast));
    EXPECT_TRUE(ParseFlvStream(flv_fast, flv_hdr_fast, tags_fast));
    // 1 AVC SeqHeader + (target_frames - 1) flushed video frames = target_frames tags total.
    EXPECT_EQ(tags_fast.size(), static_cast<size_t>(target_frames));

    ::close(fd_fast);
    ::close(fd_slow);
    ::close(cam_fd);
}

// 5. Mid-stream upstream BYE closes active streaming HTTP-FLV viewer cleanly + max_connections limit.
void TestMidStreamUpstreamByeAndMaxConnections() {
    TestGateway gw(1000);
    const size_t initial_free_ports = gw.port_pool.FreeCount();
    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    gw.RegisterCamera(cam_fd, cam_port, kDev1);

    int fd = CreateNonBlockingTcpClient(gw.http->local_port());
    SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01};
    const std::vector<uint8_t> p1 = {0x41, 0x9A, 0x01};

    bool sent_200 = false;
    bool got_ack = false;
    bool pushed = false;
    bool sent_bye = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;
    gb28181::SipMessage last_invite;
    std::string raw;
    bool eof = false;

    auto poll = gw.loop.RunEvery(10, [&]() {
        PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack,
                            gw_rtp_port, gw_ssrc, &last_invite);
        if (got_ack && !pushed) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({sps, pps, idr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({p1}), false);
            pushed = true;
        }
        DrainTcp(fd, raw, eof);
        if (pushed && !sent_bye && raw.find("HTTP/1.1 200 OK\r\n") == 0) {
            // Camera proactively sends BYE mid-stream -> must close active HTTP-FLV viewer cleanly.
            const auto call_id = last_invite.GetHeader("call-id").value_or("");
            const auto from_hdr = last_invite.GetHeader("from").value_or("");
            const std::string bye = gb28181::BuildSipRequest(
                "BYE",
                "sip:34020000002000000001@127.0.0.1:" + std::to_string(gw.sip->local_port()),
                {
                    {"Via", "SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam_port) + ";branch=z9hG4bKbye1"},
                    {"From", std::string("<sip:") + kDev1 + "@3402000000>;tag=cam-to-tag-1"},
                    {"To", std::string(from_hdr)},
                    {"Call-ID", std::string(call_id)},
                    {"CSeq", "2 BYE"},
                    {"Max-Forwards", "70"},
                });
            SendUdpStr(cam_fd, gw.sip->local_port(), bye);
            sent_bye = true;
        }
        if (sent_bye && eof) {
            gw.loop.Quit();
        }
    });
    auto guard = gw.loop.RunAfter(1500, [&]() { gw.loop.Quit(); });
    gw.loop.Run();
    gw.loop.CancelTimer(poll);
    gw.loop.CancelTimer(guard);
    ::close(fd);
    ::close(cam_fd);

    EXPECT_TRUE(sent_bye);
    EXPECT_TRUE(eof);
    EXPECT_EQ(gw.sm->ActiveStreamCount(), 0u);
    EXPECT_EQ(gw.port_pool.FreeCount(), initial_free_ports);

    // max_connections cap test: cap=2, 3rd connection rejected immediately without FD leak.
    {
        gb28181::EventLoop loop2;
        gb28181::PortPool pool2(15100, 15110);
        gb28181::SipServerConfig scfg;
        scfg.bind_ip = "127.0.0.1";
        scfg.bind_port = 0;
        gb28181::SipServer sip2(loop2, scfg);
        EXPECT_TRUE(sip2.Start());
        gb28181::StreamManager sm2(loop2, sip2, pool2);
        gb28181::HttpServerConfig hcfg;
        hcfg.bind_ip = "127.0.0.1";
        hcfg.bind_port = 0;
        hcfg.max_connections = 2;
        gb28181::HttpServer http2(loop2, sm2, sip2.device_manager(), hcfg);
        EXPECT_TRUE(http2.Start());

        int c1 = CreateNonBlockingTcpClient(http2.local_port());
        int c2 = CreateNonBlockingTcpClient(http2.local_port());
        int c3 = -1;
        bool c3_eof = false;
        std::string c3_buf;
        auto p2_tid = loop2.RunEvery(10, [&]() {
            if (c3 < 0 && http2.active_connection_count() == 2) {
                c3 = CreateNonBlockingTcpClient(http2.local_port());
            }
            if (c3 >= 0) {
                DrainTcp(c3, c3_buf, c3_eof);
                if (c3_eof && http2.rejected_connections() >= 1) {
                    loop2.Quit();
                }
            }
        });
        auto g2 = loop2.RunAfter(800, [&]() { loop2.Quit(); });
        loop2.Run();
        loop2.CancelTimer(p2_tid);
        loop2.CancelTimer(g2);

        EXPECT_EQ(http2.active_connection_count(), 2u);
        EXPECT_TRUE(http2.rejected_connections() >= 1u);
        EXPECT_TRUE(c3_eof);
        if (c1 >= 0) ::close(c1);
        if (c2 >= 0) ::close(c2);
        if (c3 >= 0) ::close(c3);
        http2.Stop();
        sip2.Stop();
    }
}

std::vector<uint8_t> BuildH265Psm() {
    return {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04,
        0x24, 0xE0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
}

void SendH265PsFrameOverRtp(int udp_fd,
                            uint16_t dst_port,
                            uint32_t ssrc,
                            uint16_t& seq,
                            int64_t pts_ms,
                            int64_t dts_ms,
                            const std::vector<uint8_t>& annexb,
                            bool include_psm) {
    std::vector<uint8_t> ps;
    if (include_psm) {
        auto pack = gb28181_test::SpecC1PackHeader(0);
        auto psm = BuildH265Psm();
        ps.insert(ps.end(), pack.begin(), pack.end());
        ps.insert(ps.end(), psm.begin(), psm.end());
    }
    const int64_t pts_90k = pts_ms * 90LL;
    const int64_t dts_90k = dts_ms * 90LL;
    std::vector<uint8_t> pes = (pts_90k == dts_90k)
                                   ? gb28181_test::BuildPes(0xE0, pts_90k, std::nullopt, annexb)
                                   : gb28181_test::BuildPes(0xE0, pts_90k, dts_90k, annexb);
    ps.insert(ps.end(), pes.begin(), pes.end());

    const size_t kMaxChunk = 1200;
    for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
        const size_t n = std::min(kMaxChunk, ps.size() - off);
        std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                   ps.begin() + static_cast<std::ptrdiff_t>(off + n));
        const bool is_last = (off + n == ps.size());
        auto rtp = BuildRtpPacket(seq++, static_cast<uint32_t>(dts_90k), ssrc, chunk, is_last);
        SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
    }
}

std::string ResolveWebIndexHtmlPath() {
    for (const char* candidate : {"web/index.html", "../web/index.html"}) {
        std::ifstream ifs(candidate);
        if (ifs.is_open()) {
            return std::string(candidate);
        }
    }
    return "web/index.html";
}

class CountingH265Sink : public gb28181::MediaSink {
public:
    void OnStreamReady() override { ++ready_count; }
    void OnVideoConfig(const gb28181::VideoConfig& cfg) override {
        ++config_count;
        last_codec = cfg.video_codec;
    }
    void OnSequenceHeader(const std::vector<uint8_t>&,
                          const std::vector<uint8_t>&) override {}
    void OnVideoFrame(const gb28181::MediaFramePtr& frame) override {
        if (frame && frame->codec == gb28181::VideoCodec::H265) {
            ++frame_count;
        }
    }
    void OnStreamError(int, const char*) override { ++error_count; }

    size_t ready_count{0};
    size_t config_count{0};
    size_t frame_count{0};
    size_t error_count{0};
    gb28181::VideoCodec last_codec{gb28181::VideoCodec::Unknown};
};

// 6. Ticket 13 Cycle 3: H.265 HTTP-FLV 415 with RTSP hint (cold-start + concurrent H.265 viewer +
//    sole-viewer teardown/port reclaim + rtsp_port=0 + GET / web/index.html H.265 UI).
void TestH265Flv415AndWebUi() {
    const std::string web_path = ResolveWebIndexHtmlPath();
    {
        std::ifstream check_web(web_path);
        EXPECT_TRUE(check_web.is_open());
    }

    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x01, 0x60};
    const std::vector<uint8_t> sps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03};
    const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1, 0x40};
    const std::vector<uint8_t> idr = {0x26, 0x01, 0x80, 0xAA, 0xBB, 0xCC};
    const std::vector<uint8_t> trail = {0x02, 0x01, 0x80, 0x11, 0x22, 0x33};

    // Subcase A + B + D: public_ip=203.0.113.10, rtsp_port=8554, real web/index.html.
    {
        TestGateway gw(1000, 4 * 1024 * 1024, 256 * 1024, 10000, "203.0.113.10", 8554, web_path);
        const size_t initial_free_ports = gw.port_pool.FreeCount();
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw.RegisterCamera(cam_fd, cam_port, kDev1);

        // Subcase D: GET / loads real web/index.html containing H.265 badge and rtsp:// hint.
        {
            int fd = CreateNonBlockingTcpClient(gw.http->local_port());
            SendAllTcp(fd, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
            std::string resp;
            bool eof = false;
            auto poll = gw.loop.RunEvery(5, [&]() {
                DrainTcp(fd, resp, eof);
                if (eof) gw.loop.Quit();
            });
            auto guard = gw.loop.RunAfter(800, [&]() { gw.loop.Quit(); });
            gw.loop.Run();
            gw.loop.CancelTimer(poll);
            gw.loop.CancelTimer(guard);
            ::close(fd);
            EXPECT_TRUE(resp.find("HTTP/1.1 200 OK\r\n") == 0);
            EXPECT_TRUE(resp.find("video_codec") != std::string::npos);
            EXPECT_TRUE(resp.find("H.265") != std::string::npos);
            EXPECT_TRUE(resp.find("badge-hevc") != std::string::npos);
            EXPECT_TRUE(resp.find("rtsp://") != std::string::npos);
        }

        // Subcase A: Cold-start sole HTTP-FLV viewer -> H.265 detected -> 415 + RTSP URL ->
        // unsubscribe -> repeated 415 retries during IdleWait must NOT reset idle timer ->
        // BYE + 100% port reclaim on schedule.
        {
            int fd = CreateNonBlockingTcpClient(gw.http->local_port());
            SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

            bool sent_200 = false;
            bool got_ack = false;
            bool pushed = false;
            bool got_bye = false;
            uint16_t gw_rtp_port = 0;
            uint32_t gw_ssrc = 0;
            uint16_t rtp_seq = 1;
            std::string resp;
            bool eof = false;
            uint64_t first_415_ms = 0;
            uint64_t last_retry_ms = 0;
            int retry_fd = -1;
            std::string retry_resp;
            bool retry_eof = false;
            int retry_415_count = 0;
            uint64_t bye_ms = 0;

            auto poll = gw.loop.RunEvery(10, [&]() {
                std::string pkt;
                while (RecvUdpStr(cam_fd, pkt)) {
                    gb28181::SipMessage msg;
                    if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) {
                        continue;
                    }
                    if (msg.method == "INVITE" && !sent_200) {
                        gb28181::GbSdpInfo sdp;
                        if (gb28181::ParseGbSdp(msg.body, sdp)) {
                            gw_rtp_port = sdp.port;
                            gw_ssrc = sdp.ssrc;
                            SendUdpStr(cam_fd, gw.sip->local_port(),
                                       Build200OkForInvite(msg, gw_ssrc, cam_port));
                            sent_200 = true;
                        }
                    } else if (msg.method == "ACK") {
                        got_ack = true;
                    } else if (msg.method == "BYE") {
                        got_bye = true;
                        bye_ms = gb28181::EventLoop::NowMs();
                        SendUdpStr(cam_fd, gw.sip->local_port(),
                                   gb28181::BuildSipResponse(msg, 200, "OK"));
                    }
                }

                if (got_ack && !pushed) {
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                                           MakeAnnexB({vps, sps, pps, idr}), true);
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                                           MakeAnnexB({trail}), false);
                    pushed = true;
                }

                DrainTcp(fd, resp, eof);
                const uint64_t now_ms = gb28181::EventLoop::NowMs();
                if (eof && first_415_ms == 0) {
                    first_415_ms = now_ms;
                }

                // Poll with repeated FLV retries every 80ms (< idle_timeout_ms=300ms) while in IdleWait.
                if (first_415_ms > 0 && !got_bye && retry_fd < 0 && retry_415_count < 3 &&
                    (last_retry_ms == 0 || now_ms - last_retry_ms >= 80)) {
                    retry_fd = CreateNonBlockingTcpClient(gw.http->local_port());
                    if (retry_fd >= 0) {
                        retry_resp.clear();
                        retry_eof = false;
                        SendAllTcp(retry_fd,
                                   std::string("GET /live/") + kDev1 +
                                       ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
                        last_retry_ms = now_ms;
                    }
                }
                if (retry_fd >= 0) {
                    DrainTcp(retry_fd, retry_resp, retry_eof);
                    if (retry_eof) {
                        if (retry_resp.find("HTTP/1.1 415 Unsupported Media Type\r\n") == 0) {
                            ++retry_415_count;
                        }
                        ::close(retry_fd);
                        retry_fd = -1;
                    }
                }

                if (eof && got_bye && gw.sm->ActiveStreamCount() == 0 && retry_fd < 0) {
                    gw.loop.Quit();
                }
            });
            auto guard = gw.loop.RunAfter(1200, [&]() { gw.loop.Quit(); });
            gw.loop.Run();
            gw.loop.CancelTimer(poll);
            gw.loop.CancelTimer(guard);
            if (retry_fd >= 0) ::close(retry_fd);
            ::close(fd);

            EXPECT_TRUE(eof);
            EXPECT_TRUE(resp.find("HTTP/1.1 415 Unsupported Media Type\r\n") == 0);
            EXPECT_TRUE(resp.find("Content-Type: text/plain\r\n") != std::string::npos);
            EXPECT_TRUE(resp.find("Access-Control-Allow-Origin: *\r\n") != std::string::npos);
            EXPECT_TRUE(resp.find("Cache-Control: no-cache\r\n") != std::string::npos);
            EXPECT_TRUE(resp.find("rtsp://203.0.113.10:8554/live/" + std::string(kDev1)) !=
                        std::string::npos);
            EXPECT_TRUE(retry_415_count >= 2);
            EXPECT_TRUE(got_bye);
            EXPECT_TRUE(first_415_ms > 0 && bye_ms >= first_415_ms &&
                        (bye_ms - first_415_ms) < 800);
            EXPECT_EQ(gw.sm->ActiveStreamCount(), 0u);
            EXPECT_EQ(gw.port_pool.FreeCount(), initial_free_ports);
        }

        // Subcase B: Active H.265 sink (e.g. RTSP viewer) stays completely undisturbed when a
        // hot-stream HTTP-FLV request gets rejected with 415.
        {
            CountingH265Sink rtsp_sink;
            EXPECT_TRUE(gw.sm->Subscribe(kDev1, &rtsp_sink));

            bool sent_200 = false;
            bool got_ack = false;
            bool pushed_init = false;
            bool sent_flv_req = false;
            bool pushed_post_415 = false;
            bool unsubscribed_rtsp = false;
            bool got_bye = false;
            uint16_t gw_rtp_port = 0;
            uint32_t gw_ssrc = 0;
            uint16_t rtp_seq = 100;
            int flv_fd = -1;
            std::string flv_resp;
            bool flv_eof = false;
            size_t frames_before_post_415 = 0;

            auto poll = gw.loop.RunEvery(10, [&]() {
                std::string pkt;
                while (RecvUdpStr(cam_fd, pkt)) {
                    gb28181::SipMessage msg;
                    if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) {
                        continue;
                    }
                    if (msg.method == "INVITE" && !sent_200) {
                        gb28181::GbSdpInfo sdp;
                        if (gb28181::ParseGbSdp(msg.body, sdp)) {
                            gw_rtp_port = sdp.port;
                            gw_ssrc = sdp.ssrc;
                            SendUdpStr(cam_fd, gw.sip->local_port(),
                                       Build200OkForInvite(msg, gw_ssrc, cam_port));
                            sent_200 = true;
                        }
                    } else if (msg.method == "ACK") {
                        got_ack = true;
                    } else if (msg.method == "BYE") {
                        got_bye = true;
                        SendUdpStr(cam_fd, gw.sip->local_port(),
                                   gb28181::BuildSipResponse(msg, 200, "OK"));
                    }
                }

                if (got_ack && !pushed_init) {
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 2000, 2000,
                                           MakeAnnexB({vps, sps, pps, idr}), true);
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 2040, 2040,
                                           MakeAnnexB({trail}), false);
                    pushed_init = true;
                }

                if (rtsp_sink.frame_count >= 1 && !sent_flv_req) {
                    flv_fd = CreateNonBlockingTcpClient(gw.http->local_port());
                    SendAllTcp(flv_fd,
                               std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
                    sent_flv_req = true;
                }

                if (flv_fd >= 0) {
                    DrainTcp(flv_fd, flv_resp, flv_eof);
                }

                if (flv_eof && !pushed_post_415) {
                    frames_before_post_415 = rtsp_sink.frame_count;
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 2080, 2080,
                                           MakeAnnexB({trail}), false);
                    SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 2120, 2120,
                                           MakeAnnexB({trail}), false);
                    pushed_post_415 = true;
                }

                if (pushed_post_415 && !unsubscribed_rtsp &&
                    rtsp_sink.frame_count >= frames_before_post_415 + 2) {
                    gw.sm->Unsubscribe(kDev1, &rtsp_sink);
                    unsubscribed_rtsp = true;
                }

                if (unsubscribed_rtsp && got_bye && gw.sm->ActiveStreamCount() == 0) {
                    gw.loop.Quit();
                }
            });
            auto guard = gw.loop.RunAfter(2500, [&]() { gw.loop.Quit(); });
            gw.loop.Run();
            gw.loop.CancelTimer(poll);
            gw.loop.CancelTimer(guard);
            if (flv_fd >= 0) ::close(flv_fd);

            EXPECT_TRUE(flv_eof);
            EXPECT_TRUE(flv_resp.find("HTTP/1.1 415 Unsupported Media Type\r\n") == 0);
            EXPECT_TRUE(flv_resp.find("rtsp://203.0.113.10:8554/live/" + std::string(kDev1)) !=
                        std::string::npos);
            EXPECT_EQ(rtsp_sink.error_count, 0u);
            EXPECT_EQ(rtsp_sink.last_codec, gb28181::VideoCodec::H265);
            EXPECT_TRUE(rtsp_sink.frame_count >= frames_before_post_415 + 2);
            EXPECT_TRUE(got_bye);
            EXPECT_EQ(gw.sm->ActiveStreamCount(), 0u);
            EXPECT_EQ(gw.port_pool.FreeCount(), initial_free_ports);
        }

        ::close(cam_fd);
    }

    // Subcase C: rtsp_port == 0 -> 415 body must NOT emit an invalid rtsp://...:0/ URL.
    {
        TestGateway gw0(1000, 4 * 1024 * 1024, 256 * 1024, 10000, "203.0.113.10", 0 /*disabled*/,
                        web_path);
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw0.RegisterCamera(cam_fd, cam_port, kDev1);

        int fd = CreateNonBlockingTcpClient(gw0.http->local_port());
        SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

        bool sent_200 = false;
        bool got_ack = false;
        bool pushed = false;
        uint16_t gw_rtp_port = 0;
        uint32_t gw_ssrc = 0;
        uint16_t rtp_seq = 1;
        std::string resp;
        bool eof = false;

        auto poll = gw0.loop.RunEvery(10, [&]() {
            PumpCameraInviteAck(cam_fd, cam_port, gw0.sip->local_port(), sent_200, got_ack,
                                gw_rtp_port, gw_ssrc);
            if (got_ack && !pushed) {
                SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                                       MakeAnnexB({vps, sps, pps, idr}), true);
                SendH265PsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                                       MakeAnnexB({trail}), false);
                pushed = true;
            }
            DrainTcp(fd, resp, eof);
            if (eof) {
                gw0.loop.Quit();
            }
        });
        auto guard = gw0.loop.RunAfter(1500, [&]() { gw0.loop.Quit(); });
        gw0.loop.Run();
        gw0.loop.CancelTimer(poll);
        gw0.loop.CancelTimer(guard);
        ::close(fd);
        ::close(cam_fd);

        EXPECT_TRUE(eof);
        EXPECT_TRUE(resp.find("HTTP/1.1 415 Unsupported Media Type\r\n") == 0);
        EXPECT_TRUE(resp.find("H.265") != std::string::npos);
        EXPECT_TRUE(resp.find("rtsp://") == std::string::npos);
        EXPECT_TRUE(resp.find(":0/") == std::string::npos);
    }
}

// 7. Ticket 14 Cycle 4: HTTP-FLV default video-only (0x01, 0 audio tags) vs ?audio=1 G.711A/U
//    (0x05 + 0x72/0x82 TagType=8), concurrent viewer isolation, invalid ?audio=yes -> 400, H.265+?audio=1 -> 415.
void TestHttpFlvAudioOptInAndIsolation() {
    auto send_ps_raw = [](int udp_fd, uint16_t dst_port, uint32_t ssrc, uint16_t& seq,
                          const std::vector<uint8_t>& ps, uint32_t rtp_ts) {
        constexpr size_t kMaxChunk = 1200;
        for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
            const size_t n = std::min(kMaxChunk, ps.size() - off);
            std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                       ps.begin() + static_cast<std::ptrdiff_t>(off + n));
            const bool is_last = (off + n == ps.size());
            auto rtp = BuildRtpPacket(seq++, rtp_ts, ssrc, chunk, is_last);
            SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
        }
    };

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01, 0x02};
    const std::vector<uint8_t> p1 = {0x41, 0x9A, 0x01, 0x02};
    const std::vector<uint8_t> psm_h264_pcma = gb28181_test::SpecC1Psm(); // 0x1B->0xE0, 0x90->0xC0
    const std::vector<uint8_t> psm_h264_pcmu = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x1B, 0xE0, 0x00, 0x00,
        0x91, 0xC0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const std::vector<uint8_t> psm_h265_pcma = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x24, 0xE0, 0x00, 0x00,
        0x90, 0xC0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };

    // Case 1: H.264 + G.711A concurrent default viewer (0x01, 0 audio tags) + ?audio=1 viewer (0x05, 0x72 tags)
    //         + invalid ?audio=yes -> 400 Bad Request.
    {
        TestGateway gw(1000);
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw.RegisterCamera(cam_fd, cam_port, kDev1);

        // Invalid ?audio=yes -> immediate 400 Bad Request
        {
            int bad_fd = CreateNonBlockingTcpClient(gw.http->local_port());
            SendAllTcp(bad_fd, std::string("GET /live/") + kDev1 + ".flv?audio=yes HTTP/1.1\r\nHost: localhost\r\n\r\n");
            std::string bad_resp;
            bool bad_eof = false;
            auto poll = gw.loop.RunEvery(5, [&]() {
                DrainTcp(bad_fd, bad_resp, bad_eof);
                if (bad_eof) gw.loop.Quit();
            });
            auto guard = gw.loop.RunAfter(600, [&]() { gw.loop.Quit(); });
            gw.loop.Run();
            gw.loop.CancelTimer(poll);
            gw.loop.CancelTimer(guard);
            ::close(bad_fd);
            EXPECT_TRUE(bad_resp.find("HTTP/1.1 400 Bad Request\r\n") == 0);
        }

        int fd_vonly = CreateNonBlockingTcpClient(gw.http->local_port());
        int fd_av = CreateNonBlockingTcpClient(gw.http->local_port());
        SendAllTcp(fd_vonly, std::string("GET /live/") + kDev1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        SendAllTcp(fd_av, std::string("GET /live/") + kDev1 + ".flv?audio=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");

        std::string raw_vonly, raw_av;
        bool eof_vonly = false, eof_av = false;
        bool sent_200 = false, got_ack = false, pushed = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;

        auto poll = gw.loop.RunEvery(10, [&]() {
            PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);
            if (got_ack && !pushed) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h264_pcma);
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 90000, 90000, MakeAnnexB({sps, pps, idr})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 93600, 93600, MakeAnnexB({p1})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, 91800, std::nullopt, std::vector<uint8_t>(320, 0xD5)));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 97200, 97200, MakeAnnexB({p1})));
                send_ps_raw(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 90000);
                pushed = true;
            }
            DrainTcp(fd_vonly, raw_vonly, eof_vonly);
            DrainTcp(fd_av, raw_av, eof_av);

            std::string hv, ha;
            std::vector<uint8_t> fv, fa, hfv, hfa;
            std::vector<ParsedFlvTag> tv, ta;
            if (DecodeHttpChunkedBody(raw_vonly, hv, fv) && ParseFlvStream(fv, hfv, tv) &&
                DecodeHttpChunkedBody(raw_av, ha, fa) && ParseFlvStream(fa, hfa, ta) &&
                tv.size() >= 3 && ta.size() >= 5) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(1500, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd_vonly);
        ::close(fd_av);
        ::close(cam_fd);

        std::string hv, ha;
        std::vector<uint8_t> fv, fa, hfv, hfa;
        std::vector<ParsedFlvTag> tv, ta;
        EXPECT_TRUE(DecodeHttpChunkedBody(raw_vonly, hv, fv));
        EXPECT_TRUE(ParseFlvStream(fv, hfv, tv));
        EXPECT_TRUE(hfv == gb28181::BuildFlvHeader(false)); // 0x01 video-only
        size_t vonly_audio_tags = 0;
        for (const auto& t : tv) {
            if (t.tag_type == 8u) ++vonly_audio_tags;
        }
        EXPECT_EQ(vonly_audio_tags, 0u);

        EXPECT_TRUE(DecodeHttpChunkedBody(raw_av, ha, fa));
        EXPECT_TRUE(ParseFlvStream(fa, hfa, ta));
        EXPECT_TRUE(hfa == gb28181::BuildFlvHeader(true)); // 0x05 video+audio
        std::vector<ParsedFlvTag> av_audio_tags;
        for (const auto& t : ta) {
            if (t.tag_type == 8u) av_audio_tags.push_back(t);
        }
        EXPECT_TRUE(av_audio_tags.size() >= 2u);
        if (av_audio_tags.size() >= 2u) {
            EXPECT_EQ(av_audio_tags[0].data.size(), 161u);
            EXPECT_EQ(av_audio_tags[0].data[0], 0x72u); // PCMA
            EXPECT_EQ(av_audio_tags[0].dts_ms, 20u);    // 1020 - 1000
            EXPECT_EQ(av_audio_tags[1].data[0], 0x72u);
            EXPECT_EQ(av_audio_tags[1].dts_ms, 40u);    // 1040 - 1000
        }
    }

    // Case 2: H.264 + G.711U with ?audio=1 emits 0x05 header + 0x82 audio tags.
    {
        TestGateway gw(1000);
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw.RegisterCamera(cam_fd, cam_port, kDev1);

        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv?audio=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");

        std::string raw;
        bool eof = false, sent_200 = false, got_ack = false, pushed = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;

        auto poll = gw.loop.RunEvery(10, [&]() {
            PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);
            if (got_ack && !pushed) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h264_pcmu);
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 90000, 90000, MakeAnnexB({sps, pps, idr})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 93600, 93600, MakeAnnexB({p1})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, 91800, std::nullopt, std::vector<uint8_t>(160, 0xFF)));
                send_ps_raw(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 90000);
                pushed = true;
            }
            DrainTcp(fd, raw, eof);
            std::string h;
            std::vector<uint8_t> flv, fhdr;
            std::vector<ParsedFlvTag> tags;
            if (DecodeHttpChunkedBody(raw, h, flv) && ParseFlvStream(flv, fhdr, tags) && tags.size() >= 3) {
                gw.loop.Quit();
            }
        });
        auto guard = gw.loop.RunAfter(1200, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd);
        ::close(cam_fd);

        std::string h;
        std::vector<uint8_t> flv, fhdr;
        std::vector<ParsedFlvTag> tags;
        EXPECT_TRUE(DecodeHttpChunkedBody(raw, h, flv));
        EXPECT_TRUE(ParseFlvStream(flv, fhdr, tags));
        EXPECT_TRUE(fhdr == gb28181::BuildFlvHeader(true));
        bool saw_pcmu = false;
        for (const auto& t : tags) {
            if (t.tag_type == 8u && t.data.size() == 161u && t.data[0] == 0x82u) {
                saw_pcmu = true;
            }
        }
        EXPECT_TRUE(saw_pcmu);
    }

    // Case 3: H.265 + G.711A with ?audio=1 STILL returns 415 Unsupported Media Type with rtsp:// hint.
    {
        TestGateway gw(1000, 4 * 1024 * 1024, 256 * 1024, 10000, "203.0.113.10", 8554);
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw.RegisterCamera(cam_fd, cam_port, kDev1);

        int fd = CreateNonBlockingTcpClient(gw.http->local_port());
        SendAllTcp(fd, std::string("GET /live/") + kDev1 + ".flv?audio=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");

        const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x01, 0x60};
        const std::vector<uint8_t> hsps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03};
        const std::vector<uint8_t> hpps = {0x44, 0x01, 0xC1, 0x40};
        const std::vector<uint8_t> hidr = {0x26, 0x01, 0x80, 0xAA, 0xBB, 0xCC};
        const std::vector<uint8_t> htrail = {0x02, 0x01, 0x80, 0x11, 0x22, 0x33};

        std::string resp;
        bool eof = false, sent_200 = false, got_ack = false, pushed = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;

        auto poll = gw.loop.RunEvery(10, [&]() {
            PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);
            if (got_ack && !pushed) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h265_pcma);
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 90000, 90000, MakeAnnexB({vps, hsps, hpps, hidr})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 93600, 93600, MakeAnnexB({htrail})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, 91800, std::nullopt, std::vector<uint8_t>(160, 0xD5)));
                send_ps_raw(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 90000);
                pushed = true;
            }
            DrainTcp(fd, resp, eof);
            if (eof) gw.loop.Quit();
        });
        auto guard = gw.loop.RunAfter(1200, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        ::close(fd);
        ::close(cam_fd);

        EXPECT_TRUE(eof);
        EXPECT_TRUE(resp.find("HTTP/1.1 415 Unsupported Media Type\r\n") == 0);
        EXPECT_TRUE(resp.find("rtsp://203.0.113.10:8554/live/" + std::string(kDev1)) != std::string::npos);
    }

    // Case 4: ?audio=1 slow-client hitting buffer cap disconnects ONLY itself while healthy ?audio=1 sibling keeps receiving A/V.
    {
        TestGateway gw(1000, 32768 /*slow_max*/, 8192 /*write_budget*/, 5000);
        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        gw.RegisterCamera(cam_fd, cam_port, kDev1);

        int fd_fast = CreateNonBlockingTcpClient(gw.http->local_port());
        int fd_slow = CreateNonBlockingTcpClient(gw.http->local_port(), 4096);
        const std::string req = std::string("GET /live/") + kDev1 + ".flv?audio=1 HTTP/1.1\r\nHost: localhost\r\n\r\n";
        SendAllTcp(fd_fast, req);
        SendAllTcp(fd_slow, req);

        std::string raw_fast;
        bool eof_fast = false, sent_200 = false, got_ack = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;
        int pushed = 0, post_drop_pushed = 0;

        EXPECT_TRUE(gw.loop.AddFd(fd_fast, EPOLLIN, [&](uint32_t) {
            DrainTcp(fd_fast, raw_fast, eof_fast);
        }));

        auto poll = gw.loop.RunEvery(5, [&]() {
            PumpCameraInviteAck(cam_fd, cam_port, gw.sip->local_port(), sent_200, got_ack, gw_rtp_port, gw_ssrc);
            auto st = gw.sm->FindStreamStats(kDev1);
            if (got_ack && st.has_value() && (st->sinks == 2 || pushed > 0)) {
                if (gw.http->slow_client_disconnects() < 1 && pushed < 400) {
                    std::vector<uint8_t> ps;
                    const int64_t pts = 90000 + static_cast<int64_t>(pushed) * 3600;
                    if (pushed == 0) {
                        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                        gb28181_test::AppendBytes(ps, psm_h264_pcma);
                        gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts, pts, MakeAnnexB({sps, pps, idr})));
                    } else {
                        std::vector<uint8_t> big_p(6000u, 0x44u);
                        big_p[0] = 0x41; big_p[1] = 0x9A;
                        gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts, pts, MakeAnnexB({big_p})));
                    }
                    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, pts, std::nullopt, std::vector<uint8_t>(320, 0xD5)));
                    send_ps_raw(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, static_cast<uint32_t>(pts));
                    ++pushed;
                } else if (gw.http->slow_client_disconnects() >= 1 && post_drop_pushed < 3) {
                    const int64_t pts = 90000 + static_cast<int64_t>(pushed + post_drop_pushed) * 3600;
                    std::vector<uint8_t> ps;
                    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts, pts, MakeAnnexB({p1})));
                    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, pts, std::nullopt, std::vector<uint8_t>(160, 0xD5)));
                    send_ps_raw(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, static_cast<uint32_t>(pts));
                    ++post_drop_pushed;
                } else if (post_drop_pushed >= 3) {
                    gw.loop.Quit();
                }
            }
            DrainTcp(fd_fast, raw_fast, eof_fast);
        });
        auto guard = gw.loop.RunAfter(3000, [&]() { gw.loop.Quit(); });
        gw.loop.Run();
        gw.loop.CancelTimer(poll);
        gw.loop.CancelTimer(guard);
        gw.loop.DelFd(fd_fast);

        EXPECT_TRUE(!eof_fast);
        EXPECT_EQ(gw.http->slow_client_disconnects(), 1u);
        std::string h;
        std::vector<uint8_t> flv, fhdr;
        std::vector<ParsedFlvTag> tags;
        EXPECT_TRUE(DecodeHttpChunkedBody(raw_fast, h, flv));
        EXPECT_TRUE(ParseFlvStream(flv, fhdr, tags));
        EXPECT_TRUE(fhdr == gb28181::BuildFlvHeader(true));
        size_t audio_cnt = 0;
        for (const auto& t : tags) {
            if (t.tag_type == 8u && t.data.size() == 161u && t.data[0] == 0x72u) ++audio_cnt;
        }
        EXPECT_TRUE(audio_cnt >= 4u);

        ::close(fd_fast);
        ::close(fd_slow);
        ::close(cam_fd);
    }
}

} // namespace

int main() {
    TestHttpProtocolSecurityAndSlowloris();
    TestPendingTimeoutAndDisconnectCancel();
    TestLiveFlvColdStartMidJoinAndSpsPpsChange();
    TestSlowClientBackpressureAndWriteBudget();
    TestMidStreamUpstreamByeAndMaxConnections();
    TestH265Flv415AndWebUi();
    TestHttpFlvAudioOptInAndIsolation();

    if (g_failures == 0) {
        std::printf("ALL test_http_flv_server PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_http_flv_server FAILED with %d failure(s)\n", g_failures);
    return 1;
}
