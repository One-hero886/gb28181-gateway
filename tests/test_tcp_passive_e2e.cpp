#include "app/gateway_app.h"
#include "http_flv/http_server.h"
#include "media/stream_manager.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "rtp/rfc4571_framer.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <string>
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

constexpr const char* kDevTcp = "34020000001320000001";
constexpr const char* kDevUdp = "34020000001320000002";

int CreateNonBlockingTcpClient(uint16_t port) {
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

bool TryBlockingTcpConnect(uint16_t port, int& out_fd, int& out_errno) {
    out_fd = -1;
    out_errno = 0;
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        out_errno = errno;
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        out_errno = errno;
        ::close(fd);
        return false;
    }
    out_fd = fd;
    return true;
}

int CreateUdpSocket(uint16_t& out_port) {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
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
    if (n <= 0) return false;
    out.assign(buf, static_cast<size_t>(n));
    return true;
}

bool SendAllTcp(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            ::usleep(1000);
        } else {
            return false;
        }
    }
    return true;
}

bool SendAllTcpStr(int fd, const std::string& s) {
    return SendAllTcp(fd, s.data(), s.size());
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
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
            break;
        }
    }
    return got_any;
}

std::string BuildRealisticTcpActive200Sdp(const std::string& device_id, uint32_t ssrc) {
    return "v=0\r\n"
           "o=" + device_id + " 0 0 IN IP4 127.0.0.1\r\n"
           "s=Play\r\n"
           "c=IN IP4 127.0.0.1\r\n"
           "t=0 0\r\n"
           "m=video 9 TCP/RTP/AVP 96\r\n"
           "a=sendonly\r\n"
           "a=rtpmap:96 PS/90000\r\n"
           "a=setup:active\r\n"
           "a=connection:new\r\n"
           "y=" + gb28181::FormatGbSsrc(ssrc) + "\r\n";
}

std::string MakeRegisterRequest(const std::string& device_id,
                                uint16_t local_port,
                                uint16_t server_port,
                                uint32_t cseq = 1) {
    return "REGISTER sip:34020000002000000001@127.0.0.1:" + std::to_string(server_port) + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(local_port) + ";rport;branch=z9hG4bKreg" +
           std::to_string(cseq) + "\r\n"
           "From: <sip:" + device_id + "@3402000000>;tag=cam" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + device_id + "@3402000000>\r\n"
           "Call-ID: reg-" + device_id + "-" + std::to_string(cseq) + "\r\n"
           "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
           "Contact: <sip:" + device_id + "@127.0.0.1:" + std::to_string(local_port) + ">\r\n"
           "Expires: 3600\r\n"
           "Content-Length: 0\r\n\r\n";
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

std::vector<uint8_t> BuildPsFrame(int64_t pts_ms,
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
    auto pes = (pts_90k == dts_90k)
                   ? gb28181_test::BuildPes(0xE0, pts_90k, std::nullopt, annexb)
                   : gb28181_test::BuildPes(0xE0, pts_90k, dts_90k, annexb);
    ps.insert(ps.end(), pes.begin(), pes.end());
    return ps;
}

void SendPsFrameOverTcpRfc4571(int tcp_fd,
                               uint32_t ssrc,
                               uint16_t& seq,
                               int64_t pts_ms,
                               int64_t dts_ms,
                               const std::vector<uint8_t>& annexb,
                               bool include_psm) {
    auto ps = BuildPsFrame(pts_ms, dts_ms, annexb, include_psm);
    const size_t kMaxChunk = 1200;
    std::vector<uint8_t> wire;
    for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
        const size_t n = std::min(kMaxChunk, ps.size() - off);
        std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                   ps.begin() + static_cast<std::ptrdiff_t>(off + n));
        auto rtp = BuildRtpPacket(seq++, static_cast<uint32_t>(dts_ms * 90LL), ssrc, chunk, off + n == ps.size());
        auto framed = gb28181::BuildRfc4571Frame(rtp.data(), rtp.size());
        wire.insert(wire.end(), framed.begin(), framed.end());
    }
    // Send in 2 pieces splitting across header/payload to exercise partial framing too.
    if (wire.size() > 5) {
        SendAllTcp(tcp_fd, wire.data(), 5);
        SendAllTcp(tcp_fd, wire.data() + 5, wire.size() - 5);
    } else if (!wire.empty()) {
        SendAllTcp(tcp_fd, wire.data(), wire.size());
    }
}

void SendPsFrameOverUdp(int udp_fd,
                        uint16_t dst_port,
                        uint32_t ssrc,
                        uint16_t& seq,
                        int64_t pts_ms,
                        int64_t dts_ms,
                        const std::vector<uint8_t>& annexb,
                        bool include_psm) {
    auto ps = BuildPsFrame(pts_ms, dts_ms, annexb, include_psm);
    const size_t kMaxChunk = 1200;
    for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
        const size_t n = std::min(kMaxChunk, ps.size() - off);
        std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                   ps.begin() + static_cast<std::ptrdiff_t>(off + n));
        auto rtp = BuildRtpPacket(seq++, static_cast<uint32_t>(dts_ms * 90LL), ssrc, chunk, off + n == ps.size());
        SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
    }
}

bool DecodeHttpChunkedBody(const std::string& raw,
                           std::string& headers_out,
                           std::vector<uint8_t>& body_out) {
    const size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) return false;
    headers_out = raw.substr(0, sep + 4);
    body_out.clear();
    size_t pos = sep + 4;
    while (pos < raw.size()) {
        const size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string::npos) break;
        const std::string hex_len = raw.substr(pos, crlf - pos);
        if (hex_len.empty()) return false;
        size_t chunk_len = 0;
        for (char c : hex_len) {
            chunk_len *= 16;
            if (c >= '0' && c <= '9') chunk_len += static_cast<size_t>(c - '0');
            else if (c >= 'a' && c <= 'f') chunk_len += static_cast<size_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') chunk_len += static_cast<size_t>(c - 'A' + 10);
            else return false;
        }
        pos = crlf + 2;
        if (chunk_len == 0) break;
        if (pos + chunk_len + 2 > raw.size()) break;
        body_out.insert(body_out.end(),
                        reinterpret_cast<const uint8_t*>(raw.data() + pos),
                        reinterpret_cast<const uint8_t*>(raw.data() + pos + chunk_len));
        if (raw[pos + chunk_len] != '\r' || raw[pos + chunk_len + 1] != '\n') return false;
        pos += chunk_len + 2;
    }
    return true;
}

struct ParsedFlvTag {
    uint8_t tag_type{0};
    uint32_t data_size{0};
    uint32_t dts_ms{0};
    uint8_t frame_type{0};
    uint8_t avc_pkt_type{0};
    int32_t cts_ms{0};
};

bool ParseFlvStream(const std::vector<uint8_t>& flv,
                    std::vector<uint8_t>& header_out,
                    std::vector<ParsedFlvTag>& tags_out) {
    if (flv.size() < 13) return false;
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
        if (pos + 11 + t.data_size + 4 > flv.size()) break;
        if (t.tag_type == 9 && t.data_size >= 5) {
            t.frame_type = (flv[pos + 11] >> 4) & 0x0Fu;
            t.avc_pkt_type = flv[pos + 12];
            uint32_t ucts = (static_cast<uint32_t>(flv[pos + 13]) << 16) |
                            (static_cast<uint32_t>(flv[pos + 14]) << 8) |
                            static_cast<uint32_t>(flv[pos + 15]);
            if (ucts & 0x800000u) ucts |= 0xFF000000u;
            t.cts_ms = static_cast<int32_t>(ucts);
        }
        tags_out.push_back(t);
        pos += 11 + t.data_size + 4;
    }
    return true;
}

void RegisterCamera(gb28181::EventLoop& loop,
                    int cam_fd,
                    uint16_t cam_port,
                    uint16_t sip_port,
                    const std::string& dev_id) {
    SendUdpStr(cam_fd, sip_port, MakeRegisterRequest(dev_id, cam_port, sip_port));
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

std::string FetchHttpOnce(gb28181::EventLoop& loop, uint16_t http_port, const std::string& req) {
    int fd = CreateNonBlockingTcpClient(http_port);
    EXPECT_TRUE(fd >= 0);
    SendAllTcpStr(fd, req);
    std::string resp;
    bool eof = false;
    auto poll = loop.RunEvery(5, [&]() {
        DrainTcp(fd, resp, eof);
        if (eof) loop.Quit();
    });
    auto guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);
    ::close(fd);
    return resp;
}

// Case 1: ?transport=tcp triggers TCP Passive INVITE + active camera TCP connect + 200 OK SSRC override
//         + FLV output + /api/streams transport field + sibling UDP stream isolation on illegal frame length
//         + 100% port reclamation.
void TestTcpPassiveQueryOverrideAndSiblingUdpIsolation() {
    gb28181::EventLoop loop;
    gb28181::PortPool port_pool(15200, 15220);
    const size_t initial_ports = port_pool.FreeCount();

    gb28181::SipServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.bind_port = 0;
    scfg.public_ip = "127.0.0.1";
    scfg.password = "";
    scfg.invite_t1_ms = 100;
    gb28181::SipServer sip(loop, scfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig mcfg;
    mcfg.invite_timeout_ms = 1000;
    mcfg.upstream_timeout_ms = 1500;
    mcfg.idle_timeout_ms = 150;
    mcfg.default_transport = gb28181::RtpTransportMode::Udp;
    gb28181::StreamManager sm(loop, sip, port_pool, mcfg);

    gb28181::HttpServerConfig hcfg;
    hcfg.bind_ip = "127.0.0.1";
    hcfg.bind_port = 0;
    gb28181::HttpServer http(loop, sm, sip.device_manager(), hcfg);
    EXPECT_TRUE(http.Start());

    uint16_t cam_tcp_port = 0;
    uint16_t cam_udp_port = 0;
    int cam_tcp_fd = CreateUdpSocket(cam_tcp_port);
    int cam_udp_fd = CreateUdpSocket(cam_udp_port);
    EXPECT_TRUE(cam_tcp_fd >= 0);
    EXPECT_TRUE(cam_udp_fd >= 0);

    RegisterCamera(loop, cam_tcp_fd, cam_tcp_port, sip.local_port(), kDevTcp);
    RegisterCamera(loop, cam_udp_fd, cam_udp_port, sip.local_port(), kDevUdp);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01, 0x02};
    const std::vector<uint8_t> p_slice = {0x41, 0x9A, 0x01, 0x02};

    int viewer_tcp_fd = CreateNonBlockingTcpClient(http.local_port());
    int viewer_udp_fd = CreateNonBlockingTcpClient(http.local_port());
    EXPECT_TRUE(viewer_tcp_fd >= 0);
    EXPECT_TRUE(viewer_udp_fd >= 0);

    SendAllTcpStr(viewer_tcp_fd,
                  std::string("GET /live/") + kDevTcp + ".flv?transport=tcp HTTP/1.1\r\nHost: localhost\r\n\r\n");
    SendAllTcpStr(viewer_udp_fd,
                  std::string("GET /live/") + kDevUdp + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

    bool tcp_got_invite = false;
    bool tcp_invite_sdp_ok = false;
    bool tcp_got_ack = false;
    bool tcp_got_bye = false;
    bool second_tcp_rejected = false;
    uint16_t gw_tcp_port = 0;
    constexpr uint32_t kOverriddenTcpSsrc = 200000001u;
    int cam_media_tcp_fd = -1;
    uint16_t tcp_seq = 10;

    bool udp_got_invite = false;
    bool udp_invite_sdp_ok = false;
    bool udp_got_ack = false;
    bool udp_got_bye = false;
    uint16_t gw_udp_port = 0;
    uint32_t gw_udp_ssrc = 0;
    uint16_t udp_seq = 50;

    std::string raw_tcp_flv;
    std::string raw_udp_flv;
    bool eof_tcp_viewer = false;
    bool eof_udp_viewer = false;

    bool tcp_pushed = false;
    bool udp_pushed_initial = false;
    bool checked_api_and_injected_fault = false;
    bool udp_pushed_after_fault = false;
    size_t udp_tags_before_fault = 0;
    size_t udp_tags_after_fault = 0;
    std::string api_json_during_live;

    auto poll = loop.RunEvery(10, [&]() {
        // Pump Camera 1 (TCP Passive) SIP.
        std::string pkt;
        while (RecvUdpStr(cam_tcp_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !tcp_got_invite) {
                tcp_got_invite = true;
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_tcp_port = sdp.port;
                    tcp_invite_sdp_ok =
                        (sdp.transport == gb28181::RtpTransportMode::TcpPassive) &&
                        (sdp.setup == "passive") &&
                        (sdp.connection == "new") &&
                        (msg.body.find("TCP/RTP/AVP 96") != std::string::npos) &&
                        (msg.body.find("a=setup:passive") != std::string::npos) &&
                        (msg.body.find("a=connection:new") != std::string::npos);
                    // Override SSRC in realistic RFC 4145 200 OK SDP (a=setup:active, a=sendonly, port 9).
                    const std::string ok_sdp = BuildRealisticTcpActive200Sdp(kDevTcp, kOverriddenTcpSsrc);
                    const std::string ok_resp = gb28181::BuildSipResponse(
                        msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ok_sdp, "cam-tcp-tag");
                    SendUdpStr(cam_tcp_fd, sip.local_port(), ok_resp);
                }
            } else if (msg.method == "ACK") {
                tcp_got_ack = true;
            } else if (msg.method == "BYE") {
                tcp_got_bye = true;
            }
        }

        // Pump Camera 2 (UDP) SIP.
        while (RecvUdpStr(cam_udp_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !udp_got_invite) {
                udp_got_invite = true;
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_udp_port = sdp.port;
                    gw_udp_ssrc = sdp.ssrc;
                    udp_invite_sdp_ok = (sdp.transport == gb28181::RtpTransportMode::Udp) &&
                                        (msg.body.find("RTP/AVP 96") != std::string::npos);
                    const std::string ok_sdp = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDevUdp, "127.0.0.1", cam_udp_port,
                        gw_udp_ssrc, gb28181::RtpTransportMode::Udp);
                    const std::string ok_resp = gb28181::BuildSipResponse(
                        msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ok_sdp, "cam-udp-tag");
                    SendUdpStr(cam_udp_fd, sip.local_port(), ok_resp);
                }
            } else if (msg.method == "ACK") {
                udp_got_ack = true;
            } else if (msg.method == "BYE") {
                udp_got_bye = true;
            }
        }

        // Camera 1 active TCP connect + RFC 4571 media push.
        if (tcp_got_ack && !tcp_pushed && gw_tcp_port != 0) {
            int err = 0;
            if (TryBlockingTcpConnect(gw_tcp_port, cam_media_tcp_fd, err)) {
                // Send 1 wrong-SSRC packet (must be ignored), then valid overridden-SSRC PS frames.
                auto bad_rtp = BuildRtpPacket(1, 0, 999999999u, {0x00, 0x00, 0x01, 0xBA});
                auto bad_framed = gb28181::BuildRfc4571Frame(bad_rtp.data(), bad_rtp.size());
                SendAllTcp(cam_media_tcp_fd, bad_framed.data(), bad_framed.size());

                SendPsFrameOverTcpRfc4571(cam_media_tcp_fd, kOverriddenTcpSsrc, tcp_seq,
                                          1080, 1000, MakeAnnexB({sps, pps, idr}), true);
                SendPsFrameOverTcpRfc4571(cam_media_tcp_fd, kOverriddenTcpSsrc, tcp_seq,
                                          1040, 1040, MakeAnnexB({p_slice}), false);
                SendPsFrameOverTcpRfc4571(cam_media_tcp_fd, kOverriddenTcpSsrc, tcp_seq,
                                          1080, 1080, MakeAnnexB({p_slice}), false);
                tcp_pushed = true;
            }
        }

        // Camera 2 UDP media push.
        if (udp_got_ack && !udp_pushed_initial && gw_udp_port != 0) {
            SendPsFrameOverUdp(cam_udp_fd, gw_udp_port, gw_udp_ssrc, udp_seq,
                               2000, 2000, MakeAnnexB({sps, pps, idr}), true);
            SendPsFrameOverUdp(cam_udp_fd, gw_udp_port, gw_udp_ssrc, udp_seq,
                               2040, 2040, MakeAnnexB({p_slice}), false);
            SendPsFrameOverUdp(cam_udp_fd, gw_udp_port, gw_udp_ssrc, udp_seq,
                               2080, 2080, MakeAnnexB({p_slice}), false);
            udp_pushed_initial = true;
        }

        DrainTcp(viewer_tcp_fd, raw_tcp_flv, eof_tcp_viewer);
        DrainTcp(viewer_udp_fd, raw_udp_flv, eof_udp_viewer);

        // Once BOTH viewers received FLV Header + SeqHdr + IDR + P, verify second-connect rejection,
        // inspect /api/streams JSON, then inject illegal RFC 4571 length (< 12) on TCP stream!
        if (!checked_api_and_injected_fault && tcp_pushed && udp_pushed_initial) {
            std::string h1, h2;
            std::vector<uint8_t> flv1, flv2, hdr1, hdr2;
            std::vector<ParsedFlvTag> tags1, tags2;
            if (DecodeHttpChunkedBody(raw_tcp_flv, h1, flv1) && ParseFlvStream(flv1, hdr1, tags1) &&
                tags1.size() >= 3 &&
                DecodeHttpChunkedBody(raw_udp_flv, h2, flv2) && ParseFlvStream(flv2, hdr2, tags2) &&
                tags2.size() >= 3) {
                // Verify 2nd TCP connection to gw_tcp_port is rejected (listen_fd closed after 1st accept).
                int extra_fd = -1;
                int extra_err = 0;
                const bool ok2 = TryBlockingTcpConnect(gw_tcp_port, extra_fd, extra_err);
                if (extra_fd >= 0) ::close(extra_fd);
                second_tcp_rejected = (!ok2 && extra_err == ECONNREFUSED);

                // Snapshot /api/streams JSON directly via BuildStreamsJson contract (and HTTP in separate step).
                api_json_during_live = gb28181::BuildStreamsJson(sip.device_manager().ListDevices(), sm.ListStreams());
                udp_tags_before_fault = tags2.size();

                // Inject illegal RFC 4571 frame length = 5 (< 12) on TCP camera socket.
                const uint8_t bad_frame[7] = {0x00, 0x05, 0xDE, 0xAD, 0xBE, 0xEF, 0x00};
                SendAllTcp(cam_media_tcp_fd, bad_frame, sizeof(bad_frame));
                checked_api_and_injected_fault = true;
            }
        }

        // After TCP stream is torn down (BYE + viewer EOF), push MORE UDP frames and verify sibling UDP survives!
        if (checked_api_and_injected_fault && eof_tcp_viewer && tcp_got_bye && !udp_pushed_after_fault) {
            SendPsFrameOverUdp(cam_udp_fd, gw_udp_port, gw_udp_ssrc, udp_seq,
                               2120, 2120, MakeAnnexB({p_slice}), false);
            SendPsFrameOverUdp(cam_udp_fd, gw_udp_port, gw_udp_ssrc, udp_seq,
                               2160, 2160, MakeAnnexB({p_slice}), false);
            udp_pushed_after_fault = true;
        }

        if (udp_pushed_after_fault) {
            std::string h2;
            std::vector<uint8_t> flv2, hdr2;
            std::vector<ParsedFlvTag> tags2;
            if (DecodeHttpChunkedBody(raw_udp_flv, h2, flv2) && ParseFlvStream(flv2, hdr2, tags2) &&
                tags2.size() >= udp_tags_before_fault + 2) {
                udp_tags_after_fault = tags2.size();
                loop.Quit();
            }
        }
    });
    auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);

    EXPECT_TRUE(tcp_got_invite);
    EXPECT_TRUE(tcp_invite_sdp_ok);
    EXPECT_TRUE(tcp_got_ack);
    EXPECT_TRUE(second_tcp_rejected);
    EXPECT_TRUE(udp_got_invite);
    EXPECT_TRUE(udp_invite_sdp_ok);
    EXPECT_TRUE(udp_got_ack);
    EXPECT_TRUE(checked_api_and_injected_fault);
    EXPECT_TRUE(eof_tcp_viewer);
    EXPECT_TRUE(tcp_got_bye);
    EXPECT_TRUE(!eof_udp_viewer);
    EXPECT_TRUE(!udp_got_bye);
    EXPECT_TRUE(udp_tags_after_fault >= udp_tags_before_fault + 2);

    // Check FLV stream output from TCP Passive path (including B-frame CTS = 80ms).
    {
        std::string h;
        std::vector<uint8_t> flv, hdr;
        std::vector<ParsedFlvTag> tags;
        EXPECT_TRUE(DecodeHttpChunkedBody(raw_tcp_flv, h, flv));
        EXPECT_TRUE(h.find("HTTP/1.1 200 OK\r\n") == 0);
        EXPECT_TRUE(ParseFlvStream(flv, hdr, tags));
        EXPECT_EQ(hdr.size(), 13u);
        if (hdr.size() >= 3u) {
            EXPECT_EQ(hdr[0], 'F');
            EXPECT_EQ(hdr[1], 'L');
            EXPECT_EQ(hdr[2], 'V');
        }
        EXPECT_TRUE(tags.size() >= 3u);
        if (tags.size() >= 3u) {
            EXPECT_EQ(tags[0].avc_pkt_type, 0u); // AVC Sequence Header
            EXPECT_EQ(tags[1].frame_type, 1u);   // IDR keyframe
            EXPECT_EQ(tags[1].avc_pkt_type, 1u);
            EXPECT_EQ(tags[1].dts_ms, 0u);
            EXPECT_EQ(tags[1].cts_ms, 80);       // PTS(1080) - DTS(1000)
        }
    }

    // Check /api/streams transport reporting for both streams.
    EXPECT_TRUE(api_json_during_live.find("\"transport\":\"tcp_passive\"") != std::string::npos);
    EXPECT_TRUE(api_json_during_live.find("\"transport\":\"udp\"") != std::string::npos);

    // Only UDP stream remains active, and TCP stream's port is already reclaimed!
    EXPECT_EQ(sm.ActiveStreamCount(), 1u);
    EXPECT_EQ(port_pool.FreeCount(), initial_ports - 1u);

    // Also verify HTTP GET /api/streams returns `"transport":"udp"` for the surviving stream.
    const std::string api_http = FetchHttpOnce(loop, http.local_port(),
                                               "GET /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(api_http.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(api_http.find("\"transport\":\"udp\"") != std::string::npos);

    // Close UDP viewer -> IdleWait (150ms) -> BYE + 100% port reclamation.
    ::close(viewer_udp_fd);
    viewer_udp_fd = -1;
    auto idle_poll = loop.RunEvery(10, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_udp_fd, pkt)) {
            if (pkt.find("BYE ") == 0) udp_got_bye = true;
        }
        if (sm.ActiveStreamCount() == 0 && udp_got_bye) {
            loop.Quit();
        }
    });
    auto idle_guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(idle_poll);
    loop.CancelTimer(idle_guard);

    EXPECT_TRUE(udp_got_bye);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(port_pool.FreeCount(), initial_ports);

    if (cam_media_tcp_fd >= 0) ::close(cam_media_tcp_fd);
    ::close(viewer_tcp_fd);
    ::close(cam_tcp_fd);
    ::close(cam_udp_fd);
    http.Stop();
    sip.Stop();
}

// Case 2: Camera accepts INVITE (200 OK) for TCP Passive, receives ACK, but NEVER opens TCP connection ->
//         invite_timeout_ms expires -> HTTP 504 Gateway Timeout + BYE + 100% port reclamation.
void TestTcpPassiveNoConnectTimeout504AndPortReclaim() {
    gb28181::EventLoop loop;
    gb28181::PortPool port_pool(15300, 15320);
    const size_t initial_ports = port_pool.FreeCount();

    gb28181::SipServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.bind_port = 0;
    scfg.public_ip = "127.0.0.1";
    scfg.password = "";
    scfg.invite_t1_ms = 80;
    gb28181::SipServer sip(loop, scfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig mcfg;
    mcfg.invite_timeout_ms = 250; // shortened from 5000ms for deterministic fast test
    mcfg.upstream_timeout_ms = 1000;
    mcfg.idle_timeout_ms = 200;
    gb28181::StreamManager sm(loop, sip, port_pool, mcfg);

    gb28181::HttpServerConfig hcfg;
    hcfg.bind_ip = "127.0.0.1";
    hcfg.bind_port = 0;
    gb28181::HttpServer http(loop, sm, sip.device_manager(), hcfg);
    EXPECT_TRUE(http.Start());

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterCamera(loop, cam_fd, cam_port, sip.local_port(), kDevTcp);

    int viewer_fd = CreateNonBlockingTcpClient(http.local_port());
    EXPECT_TRUE(viewer_fd >= 0);
    SendAllTcpStr(viewer_fd,
                  std::string("GET /live/") + kDevTcp + ".flv?transport=tcp HTTP/1.1\r\nHost: localhost\r\n\r\n");

    bool sent_200 = false;
    bool got_ack = false;
    bool got_bye = false;
    bool invite_is_tcp = false;
    std::string resp;
    bool viewer_eof = false;

    auto poll = loop.RunEvery(10, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    invite_is_tcp = (sdp.transport == gb28181::RtpTransportMode::TcpPassive);
                    const std::string ok_sdp = BuildRealisticTcpActive200Sdp(kDevTcp, sdp.ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(msg, 200, "OK",
                                                         {{"Content-Type", "APPLICATION/SDP"}},
                                                         ok_sdp, "cam-noclient"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            } else if (msg.method == "BYE") {
                got_bye = true;
            }
        }
        DrainTcp(viewer_fd, resp, viewer_eof);
        if (viewer_eof && got_bye && sm.ActiveStreamCount() == 0) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(1200, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);

    EXPECT_TRUE(invite_is_tcp);
    EXPECT_TRUE(sent_200);
    EXPECT_TRUE(got_ack);
    EXPECT_TRUE(got_bye);
    EXPECT_TRUE(viewer_eof);
    EXPECT_TRUE(resp.find("HTTP/1.1 504 Gateway Timeout\r\n") == 0);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(port_pool.FreeCount(), initial_ports);

    ::close(viewer_fd);
    ::close(cam_fd);
    http.Stop();
    sip.Stop();
}

// Case 3: GatewayApp wires GatewayConfig::rtp_transport = TcpPassive as default (no ?transport= query),
//         handles upstream TCP silence timeout + peer FIN teardown + ?transport=udp override,
//         reclaiming 100% of RTP ports each time.
void TestGatewayAppDefaultTcpPassiveSilenceFinAndUdpOverride() {
    gb28181::EventLoop loop;
    gb28181::GatewayConfig cfg;
    cfg.sip_ip = "127.0.0.1";
    cfg.sip_port = 0;
    cfg.public_ip = "127.0.0.1";
    cfg.password = "";
    cfg.http_port = 0;
    cfg.rtsp_port = 0;
    cfg.rtp_port_min = 15400;
    cfg.rtp_port_max = 15420;
    cfg.rtp_transport = gb28181::RtpTransportMode::TcpPassive;
    cfg.invite_timeout_ms = 1000;
    cfg.upstream_timeout_ms = 250; // shortened from 10000ms for deterministic fast test
    cfg.idle_timeout_ms = 200;

    gb28181::GatewayApp app(loop, cfg);
    std::string err;
    EXPECT_TRUE(app.Start(&err));
    const size_t initial_ports = app.available_rtp_ports();

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterCamera(loop, cam_fd, cam_port, app.sip_port(), kDevTcp);

    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01, 0x02};
    const std::vector<uint8_t> p_slice = {0x41, 0x9A, 0x01, 0x02};

    // 3a. Default tcp_passive (no query param) -> stream -> TCP silence > 250ms -> teardown + port reclaim.
    {
        int viewer_fd = CreateNonBlockingTcpClient(app.http_port());
        SendAllTcpStr(viewer_fd,
                      std::string("GET /live/") + kDevTcp + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

        bool invite_is_tcp = false;
        bool sent_200 = false;
        bool got_ack = false;
        bool got_bye = false;
        bool pushed = false;
        uint16_t gw_port = 0;
        uint32_t gw_ssrc = 0;
        uint16_t seq = 1;
        int cam_tcp = -1;
        std::string raw_flv;
        bool viewer_eof = false;

        auto poll = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        invite_is_tcp = (sdp.transport == gb28181::RtpTransportMode::TcpPassive);
                        const std::string ok_sdp = BuildRealisticTcpActive200Sdp(kDevTcp, gw_ssrc);
                        SendUdpStr(cam_fd, app.sip_port(),
                                   gb28181::BuildSipResponse(msg, 200, "OK",
                                                             {{"Content-Type", "APPLICATION/SDP"}},
                                                             ok_sdp, "cam-silence"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    got_bye = true;
                }
            }
            if (got_ack && !pushed && gw_port != 0) {
                int cerr = 0;
                if (TryBlockingTcpConnect(gw_port, cam_tcp, cerr)) {
                    SendPsFrameOverTcpRfc4571(cam_tcp, gw_ssrc, seq, 1000, 1000,
                                              MakeAnnexB({sps, pps, idr}), true);
                    SendPsFrameOverTcpRfc4571(cam_tcp, gw_ssrc, seq, 1040, 1040,
                                              MakeAnnexB({p_slice}), false);
                    pushed = true; // Keep cam_tcp open, go silent -> expect upstream_timeout_ms!
                }
            }
            DrainTcp(viewer_fd, raw_flv, viewer_eof);
            if (viewer_eof && got_bye && app.active_stream_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_TRUE(invite_is_tcp);
        EXPECT_TRUE(pushed);
        EXPECT_TRUE(raw_flv.find("HTTP/1.1 200 OK\r\n") == 0);
        EXPECT_TRUE(got_bye);
        EXPECT_TRUE(viewer_eof);
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.available_rtp_ports(), initial_ports);
        if (cam_tcp >= 0) ::close(cam_tcp);
        ::close(viewer_fd);
    }

    // 3b. Peer TCP FIN after Streaming -> immediate teardown + BYE + 100% port reclaim.
    {
        int viewer_fd = CreateNonBlockingTcpClient(app.http_port());
        SendAllTcpStr(viewer_fd,
                      std::string("GET /live/") + kDevTcp + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

        bool sent_200 = false;
        bool got_ack = false;
        bool got_bye = false;
        bool pushed = false;
        bool sent_fin = false;
        uint16_t gw_port = 0;
        uint32_t gw_ssrc = 0;
        uint16_t seq = 1;
        int cam_tcp = -1;
        std::string raw_flv;
        bool viewer_eof = false;

        auto poll = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ok_sdp = BuildRealisticTcpActive200Sdp(kDevTcp, gw_ssrc);
                        SendUdpStr(cam_fd, app.sip_port(),
                                   gb28181::BuildSipResponse(msg, 200, "OK",
                                                             {{"Content-Type", "APPLICATION/SDP"}},
                                                             ok_sdp, "cam-fin"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    got_bye = true;
                }
            }
            if (got_ack && !pushed && gw_port != 0) {
                int cerr = 0;
                if (TryBlockingTcpConnect(gw_port, cam_tcp, cerr)) {
                    SendPsFrameOverTcpRfc4571(cam_tcp, gw_ssrc, seq, 1000, 1000,
                                              MakeAnnexB({sps, pps, idr}), true);
                    SendPsFrameOverTcpRfc4571(cam_tcp, gw_ssrc, seq, 1040, 1040,
                                              MakeAnnexB({p_slice}), false);
                    pushed = true;
                }
            }
            DrainTcp(viewer_fd, raw_flv, viewer_eof);
            if (pushed && !sent_fin && raw_flv.find("HTTP/1.1 200 OK\r\n") == 0) {
                ::close(cam_tcp); // send TCP FIN
                cam_tcp = -1;
                sent_fin = true;
            }
            if (sent_fin && viewer_eof && got_bye && app.active_stream_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_TRUE(sent_fin);
        EXPECT_TRUE(got_bye);
        EXPECT_TRUE(viewer_eof);
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.available_rtp_ports(), initial_ports);
        if (cam_tcp >= 0) ::close(cam_tcp);
        ::close(viewer_fd);
    }

    // 3c. ?transport=udp overrides global tcp_passive default.
    {
        int viewer_fd = CreateNonBlockingTcpClient(app.http_port());
        SendAllTcpStr(viewer_fd,
                      std::string("GET /live/") + kDevTcp + ".flv?transport=udp HTTP/1.1\r\nHost: localhost\r\n\r\n");

        bool got_invite = false;
        bool invite_is_udp = false;
        bool got_cancel = false;
        bool closed_viewer = false;

        auto poll = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !got_invite) {
                    got_invite = true;
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        invite_is_udp = (sdp.transport == gb28181::RtpTransportMode::Udp) &&
                                        (msg.body.find("a=setup:passive") == std::string::npos);
                    }
                    if (!closed_viewer) {
                        ::close(viewer_fd);
                        viewer_fd = -1;
                        closed_viewer = true;
                    }
                } else if (msg.method == "CANCEL") {
                    got_cancel = true;
                }
            }
            if (got_cancel && app.active_stream_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_TRUE(got_invite);
        EXPECT_TRUE(invite_is_udp);
        EXPECT_TRUE(got_cancel);
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.available_rtp_ports(), initial_ports);
        if (viewer_fd >= 0) ::close(viewer_fd);
    }

    ::close(cam_fd);
    app.Stop();
}

// Case 4: Incompatible 200 OK SDP (UDP or a=setup:passive answer to TCP Passive INVITE) fails fast
//         with 502 + BYE + 100% port reclaim; warm-stream coalescing ignores conflicting ?transport=;
//         port-in-use TCP listener causes StreamManager to retry next even port cleanly.
void TestIncompatible200SdpCoalescingAndPortRetry() {
    gb28181::EventLoop loop;
    gb28181::PortPool port_pool(15500, 15510);
    const size_t initial_ports = port_pool.FreeCount();

    gb28181::SipServerConfig scfg;
    scfg.bind_ip = "127.0.0.1";
    scfg.bind_port = 0;
    scfg.public_ip = "127.0.0.1";
    scfg.password = "";
    gb28181::SipServer sip(loop, scfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig mcfg;
    mcfg.invite_timeout_ms = 2000; // long so fast 502 clearly beats timeout!
    mcfg.upstream_timeout_ms = 1000;
    mcfg.idle_timeout_ms = 150;
    gb28181::StreamManager sm(loop, sip, port_pool, mcfg);

    gb28181::HttpServerConfig hcfg;
    hcfg.bind_ip = "127.0.0.1";
    hcfg.bind_port = 0;
    gb28181::HttpServer http(loop, sm, sip.device_manager(), hcfg);
    EXPECT_TRUE(http.Start());

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterCamera(loop, cam_fd, cam_port, sip.local_port(), kDevTcp);

    // 4a. Occupy port 15500 with an external TCP listener -> StreamManager must skip 15500, bind 15502,
    //     and fail fast with 502 + BYE when device replies incompatible UDP 200 OK SDP.
    int blocker_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    EXPECT_TRUE(blocker_fd >= 0);
    {
        int reuse = 1;
        ::setsockopt(blocker_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in baddr{};
        baddr.sin_family = AF_INET;
        baddr.sin_port = htons(15500);
        ::inet_pton(AF_INET, "127.0.0.1", &baddr.sin_addr);
        EXPECT_EQ(::bind(blocker_fd, reinterpret_cast<const sockaddr*>(&baddr), sizeof(baddr)), 0);
        EXPECT_EQ(::listen(blocker_fd, 1), 0);
    }

    {
        int viewer_fd = CreateNonBlockingTcpClient(http.local_port());
        SendAllTcpStr(viewer_fd,
                      std::string("GET /live/") + kDevTcp + ".flv?transport=tcp HTTP/1.1\r\nHost: localhost\r\n\r\n");

        uint16_t offered_port = 0;
        bool got_bye = false;
        std::string resp;
        bool eof = false;

        auto poll = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && offered_port == 0) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        offered_port = sdp.port;
                        // Reply with incompatible UDP SDP to a TCP Passive INVITE!
                        const std::string bad_sdp = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDevTcp, "127.0.0.1", cam_port,
                            sdp.ssrc, gb28181::RtpTransportMode::Udp);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(msg, 200, "OK",
                                                             {{"Content-Type", "APPLICATION/SDP"}},
                                                             bad_sdp, "cam-bad-udp"));
                    }
                } else if (msg.method == "BYE") {
                    got_bye = true;
                }
            }
            DrainTcp(viewer_fd, resp, eof);
            if (eof && got_bye && sm.ActiveStreamCount() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(800, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_TRUE(offered_port != 0 && offered_port != 15500); // skipped occupied 15500
        EXPECT_TRUE(got_bye);
        EXPECT_TRUE(eof);
        EXPECT_TRUE(resp.find("HTTP/1.1 502 ") == 0); // failed fast (<800ms << 2000ms invite timeout)
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(port_pool.FreeCount(), initial_ports);
        ::close(viewer_fd);
    }
    ::close(blocker_fd);

    // 4b. Warm-stream coalescing: viewer 1 starts default UDP, viewer 2 requests ?transport=tcp ->
    //     coalesces onto existing session with 0 extra INVITEs and 0 extra ports!
    {
        int v1 = CreateNonBlockingTcpClient(http.local_port());
        SendAllTcpStr(v1, std::string("GET /live/") + kDevTcp + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

        int invite_count = 0;
        bool joined_v2 = false;
        int v2 = -1;
        size_t ports_during_coal = 0;
        size_t sinks_during_coal = 0;

        auto poll = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (gb28181::ParseSipMessage(pkt, msg) && msg.is_request && msg.method == "INVITE") {
                    ++invite_count;
                }
            }
            if (invite_count == 1 && !joined_v2) {
                v2 = CreateNonBlockingTcpClient(http.local_port());
                SendAllTcpStr(v2, std::string("GET /live/") + kDevTcp +
                                      ".flv?transport=tcp HTTP/1.1\r\nHost: localhost\r\n\r\n");
                joined_v2 = true;
            }
            if (joined_v2) {
                const auto st = sm.FindStreamStats(kDevTcp);
                if (st.has_value() && st->sinks == 2) {
                    sinks_during_coal = st->sinks;
                    ports_during_coal = port_pool.FreeCount();
                    loop.Quit();
                }
            }
        });
        auto guard = loop.RunAfter(800, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_EQ(invite_count, 1);
        EXPECT_EQ(sinks_during_coal, 2u);
        EXPECT_EQ(ports_during_coal, initial_ports - 1u);
        ::close(v1);
        if (v2 >= 0) ::close(v2);
    }

    ::close(cam_fd);
    http.Stop();
    sip.Stop();
}

} // namespace

int main() {
    TestTcpPassiveQueryOverrideAndSiblingUdpIsolation();
    TestTcpPassiveNoConnectTimeout504AndPortReclaim();
    TestGatewayAppDefaultTcpPassiveSilenceFinAndUdpOverride();
    TestIncompatible200SdpCoalescingAndPortRetry();

    if (g_failures == 0) {
        std::printf("ALL test_tcp_passive_e2e PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_tcp_passive_e2e FAILED with %d failure(s)\n", g_failures);
    return 1;
}
