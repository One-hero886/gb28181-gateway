#include "app/gateway_app.h"
#include "common/config.h"
#include "http_flv/flv_muxer.h"
#include "media/stream_manager.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "rtp/rtp_packet.h"
#include "rtsp/rtsp_codec.h"
#include "rtsp/rtsp_server.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
constexpr const char* kChOff = "34020000001320000102";
constexpr const char* kDevOffline = "34020000001320000099";

int CreateNonBlockingTcpClient(uint16_t port, int rcvbuf_bytes = 0) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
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
    bool got = false;
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            got = true;
        } else if (n == 0) {
            eof = true;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
            break;
        }
    }
    return got;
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

std::string MakeCatalogNotify(const std::string& device_id,
                              uint16_t local_port,
                              uint16_t server_port,
                              uint32_t sn,
                              const std::string& xml_body) {
    return "MESSAGE sip:34020000002000000001@127.0.0.1:" + std::to_string(server_port) + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(local_port) + ";rport;branch=z9hG4bKcat" +
           std::to_string(sn) + "\r\n"
           "From: <sip:" + device_id + "@3402000000>;tag=cat" + std::to_string(sn) + "\r\n"
           "To: <sip:34020000002000000001@3402000000>\r\n"
           "Call-ID: cat-" + device_id + "-" + std::to_string(sn) + "\r\n"
           "CSeq: 2 MESSAGE\r\n"
           "Content-Type: Application/MANSCDP+xml\r\n"
           "Content-Length: " + std::to_string(xml_body.size()) + "\r\n\r\n" + xml_body;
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

void SendPsFrameOverRtp(int udp_fd,
                        uint16_t dst_port,
                        uint32_t ssrc,
                        uint16_t& seq,
                        int64_t pts_ms,
                        int64_t dts_ms,
                        const std::vector<uint8_t>& annexb,
                        bool include_psm) {
    std::vector<uint8_t> ps;
    gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader());
    if (include_psm) {
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1SystemHeader());
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1Psm());
    }
    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts_ms * 90, dts_ms * 90, annexb));

    const uint32_t ts_90k = static_cast<uint32_t>(pts_ms * 90);
    for (size_t off = 0; off < ps.size(); off += 1200) {
        const size_t n = std::min<size_t>(1200, ps.size() - off);
        std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                   ps.begin() + static_cast<std::ptrdiff_t>(off + n));
        const bool is_last = (off + n == ps.size());
        auto rtp = BuildRtpPacket(seq++, ts_90k, ssrc, chunk, is_last);
        (void)SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
    }
}

void RegisterDevice(gb28181::EventLoop& loop,
                    gb28181::SipServer& sip,
                    int cam_fd,
                    uint16_t cam_port,
                    const std::string& device_id,
                    const std::string* optional_catalog_xml = nullptr) {
    EXPECT_TRUE(SendUdpStr(cam_fd, sip.local_port(), MakeRegisterRequest(device_id, cam_port, sip.local_port())));
    bool registered = false;
    bool sent_catalog = (optional_catalog_xml == nullptr);
    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg)) continue;
            if (!msg.is_request && msg.status_code == 200) {
                registered = true;
            } else if (msg.is_request && msg.method == "MESSAGE" && !sent_catalog) {
                SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                auto sn_pos = msg.body.find("<SN>");
                auto sn_end = msg.body.find("</SN>");
                uint32_t sn = 1;
                if (sn_pos != std::string::npos && sn_end != std::string::npos && sn_end > sn_pos + 4) {
                    sn = static_cast<uint32_t>(std::stoul(msg.body.substr(sn_pos + 4, sn_end - sn_pos - 4)));
                }
                std::string xml = *optional_catalog_xml;
                const std::string placeholder = "__SN__";
                const size_t p = xml.find(placeholder);
                if (p != std::string::npos) xml.replace(p, placeholder.size(), std::to_string(sn));
                SendUdpStr(cam_fd, sip.local_port(), MakeCatalogNotify(device_id, cam_port, sip.local_port(), sn, xml));
                sent_catalog = true;
            }
        }
        if (registered && sent_catalog && sip.device_manager().FindDevice(device_id).has_value()) {
            if (optional_catalog_xml == nullptr ||
                sip.device_manager().FindDevice(device_id)->has_catalog) {
                loop.Quit();
            }
        }
    });
    auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);
    EXPECT_TRUE(registered);
    EXPECT_TRUE(sent_catalog);
}

void TestConfigRtspFields() {
    gb28181::GatewayConfig def_cfg;
    EXPECT_EQ(def_cfg.rtsp_port, 8554);
    EXPECT_EQ(def_cfg.rtsp_udp_session_timeout_ms, 60000u);

    gb28181::GatewayConfig parsed;
    std::string err;
    EXPECT_TRUE(gb28181::LoadConfigFromString(
        "password = \"\"\n"
        "[rtsp]\n"
        "rtsp_port = 554\n"
        "rtsp_udp_session_timeout_ms = 30000\n",
        parsed, &err));
    EXPECT_EQ(parsed.rtsp_port, 554);
    EXPECT_EQ(parsed.rtsp_udp_session_timeout_ms, 30000u);

    gb28181::GatewayConfig disabled;
    EXPECT_TRUE(gb28181::LoadConfigFromString(
        "password = \"\"\n"
        "rtsp_port = 0\n",
        disabled, &err));
    EXPECT_EQ(disabled.rtsp_port, 0);

    gb28181::GatewayConfig bad;
    EXPECT_TRUE(!gb28181::LoadConfigFromString(
        "password = \"\"\n"
        "rtsp_port = 70000\n",
        bad, &err));

    gb28181::GatewayConfig from_file;
    const bool loaded_file = gb28181::LoadConfigFile("gateway.toml", from_file, &err) ||
                             gb28181::LoadConfigFile("../gateway.toml", from_file, &err);
    EXPECT_TRUE(loaded_file);
    EXPECT_EQ(from_file.rtsp_port, 8554);
    EXPECT_EQ(from_file.rtsp_udp_session_timeout_ms, 60000u);
}

void TestRtspLifecycleAndOptions() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15000, 15020);
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());
    gb28181::StreamManager sm(loop, sip, pool);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());
    EXPECT_TRUE(rtsp.local_port() > 0);

    // Port conflict fail-fast
    gb28181::RtspServerConfig dup_cfg = rcfg;
    dup_cfg.bind_port = rtsp.local_port();
    gb28181::RtspServer dup_rtsp(loop, sm, dup_cfg);
    EXPECT_TRUE(!dup_rtsp.Start());

    int client_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(client_fd >= 0);
    SendAllTcp(client_fd,
               "OPTIONS * RTSP/1.0\r\n"
               "CSeq: 1\r\n"
               "User-Agent: test\r\n\r\n");

    std::string resp;
    bool eof = false;
    auto tid = loop.RunEvery(5, [&]() {
        DrainTcp(client_fd, resp, eof);
        if (resp.find("\r\n\r\n") != std::string::npos) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_TRUE(resp.find("RTSP/1.0 200 OK\r\n") == 0);
    EXPECT_TRUE(resp.find("CSeq: 1\r\n") != std::string::npos);
    EXPECT_TRUE(resp.find("Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n") != std::string::npos);

    // Malformed / missing CSeq on second request -> 400
    resp.clear();
    SendAllTcp(client_fd, "OPTIONS * RTSP/1.0\r\n\r\n");
    auto tid2 = loop.RunEvery(5, [&]() {
        DrainTcp(client_fd, resp, eof);
        if (resp.find("\r\n\r\n") != std::string::npos) loop.Quit();
    });
    auto guard2 = loop.RunAfter(1000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid2);
    loop.CancelTimer(guard2);
    EXPECT_TRUE(resp.find("RTSP/1.0 400 Bad Request\r\n") == 0);

    ::close(client_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestDescribeOfflineAndOffChannel404() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15030, 15050);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());
    gb28181::StreamManager sm(loop, sip, pool);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);

    const std::string cat_xml =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response><CmdType>Catalog</CmdType><SN>__SN__</SN>"
        "<DeviceID>" + std::string(kDev1) + "</DeviceID>"
        "<SumNum>1</SumNum><DeviceList Num=\"1\">"
        "<Item><DeviceID>" + std::string(kChOff) + "</DeviceID><Name>CamOff</Name><Status>OFF</Status></Item>"
        "</DeviceList></Response>";
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1, &cat_xml);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    auto do_describe = [&](const std::string& ch, int cseq) -> std::string {
        int fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(fd >= 0);
        SendAllTcp(fd,
                   "DESCRIBE rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + ch +
                       " RTSP/1.0\r\nCSeq: " + std::to_string(cseq) + "\r\nAccept: application/sdp\r\n\r\n");
        std::string resp;
        bool eof = false;
        auto tid = loop.RunEvery(5, [&]() {
            DrainTcp(fd, resp, eof);
            if (resp.find("\r\n\r\n") != std::string::npos || eof) loop.Quit();
        });
        auto guard = loop.RunAfter(1000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);
        ::close(fd);
        return resp;
    };

    const std::string r_offline = do_describe(kDevOffline, 2);
    EXPECT_TRUE(r_offline.find("RTSP/1.0 404 Not Found\r\n") == 0);
    EXPECT_TRUE(r_offline.find("CSeq: 2\r\n") != std::string::npos);

    const std::string r_off = do_describe(kChOff, 3);
    EXPECT_TRUE(r_off.find("RTSP/1.0 404 Not Found\r\n") == 0);
    EXPECT_TRUE(r_off.find("CSeq: 3\r\n") != std::string::npos);

    // Verify 0 INVITEs sent to camera and 0 ports leaked
    std::string extra;
    bool got_invite = false;
    while (RecvUdpStr(cam_fd, extra)) {
        if (extra.find("INVITE ") == 0) got_invite = true;
    }
    EXPECT_TRUE(!got_invite);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(pool.FreeCount(), initial_ports);

    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestDescribeColdStartPendingAndSdp() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15060, 15080);
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 500;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    int client_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(client_fd >= 0);
    SendAllTcp(client_fd,
               "DESCRIBE rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1 +
                   " RTSP/1.0\r\nCSeq: 3\r\nAccept: application/sdp\r\n\r\n");

    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};

    bool sent_200 = false;
    bool got_ack = false;
    bool pushed_idr = false;
    bool resp_before_idr = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;
    std::string resp;
    bool eof = false;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "cam1"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            }
        }
        DrainTcp(client_fd, resp, eof);
        if (!pushed_idr && !resp.empty()) {
            resp_before_idr = true;
        }
        if (got_ack && !pushed_idr) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({{0x41, 0x9A, 0x22, 0x33}}), false);
            pushed_idr = true;
        }
        const size_t hdr_end = resp.find("\r\n\r\n");
        if (hdr_end != std::string::npos && resp.find("a=control:trackID=0") != std::string::npos) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_TRUE(sent_200);
    EXPECT_TRUE(got_ack);
    EXPECT_TRUE(!resp_before_idr);
    EXPECT_TRUE(resp.find("RTSP/1.0 200 OK\r\n") == 0);
    EXPECT_TRUE(resp.find("CSeq: 3\r\n") != std::string::npos);
    EXPECT_TRUE(resp.find("Content-Type: application/sdp\r\n") != std::string::npos);
    const std::string expected_base =
        "Content-Base: rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1 + "/\r\n";
    EXPECT_TRUE(resp.find(expected_base) != std::string::npos);
    EXPECT_TRUE(resp.find("profile-level-id=42C01F") != std::string::npos);
    EXPECT_TRUE(resp.find("sprop-parameter-sets=Z0LAHw==,aMuAzLI=") != std::string::npos);
    EXPECT_TRUE(resp.find("a=control:trackID=0\r\n") != std::string::npos);

    ::close(client_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestDescribeColdStartTimeout504() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15090, 15110);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 120;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    int client_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(client_fd >= 0);
    SendAllTcp(client_fd,
               "DESCRIBE rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1 +
                   " RTSP/1.0\r\nCSeq: 4\r\n\r\n");

    std::string resp;
    bool eof = false;
    auto tid = loop.RunEvery(5, [&]() {
        DrainTcp(client_fd, resp, eof);
        if (resp.find("\r\n\r\n") != std::string::npos) loop.Quit();
    });
    auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_TRUE(resp.find("RTSP/1.0 504 Gateway Timeout\r\n") == 0);
    EXPECT_TRUE(resp.find("CSeq: 4\r\n") != std::string::npos);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(pool.FreeCount(), initial_ports);

    ::close(client_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestDescribeAbandonedDisconnectAndIdleTimeout() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15120, 15140);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 80;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    rcfg.idle_setup_timeout_ms = 120;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    // Subcase A: client disconnects while PendingDescribe -> stream cancelled & port returned
    {
        int fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(fd >= 0);
        SendAllTcp(fd,
                   "DESCRIBE rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1 +
                       " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
        bool closed_client = false;
        auto tid = loop.RunEvery(5, [&]() {
            if (!closed_client && sm.ActiveStreamCount() == 1) {
                ::close(fd);
                fd = -1;
                closed_client = true;
            }
            if (closed_client && sm.ActiveStreamCount() == 0 && pool.FreeCount() == initial_ports) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);
        if (fd >= 0) ::close(fd);
        EXPECT_TRUE(closed_client);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_ports);
        // Drain any leftover INVITE/CANCEL/BYE UDP packets on cam_fd
        std::string drain;
        while (RecvUdpStr(cam_fd, drain)) {}
    }

    // Subcase B: client gets DESCRIBE 200 OK then stays silent -> idle_setup_timeout_ms closes & reclaims
    {
        int fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(fd >= 0);
        SendAllTcp(fd,
                   "DESCRIBE rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1 +
                       " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
        const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
        const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
        const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};
        bool sent_200 = false;
        bool got_ack = false;
        bool pushed_idr = false;
        bool got_bye = false;
        uint16_t gw_rtp_port = 0;
        uint32_t gw_ssrc = 0;
        uint16_t rtp_seq = 1;
        std::string resp;
        bool eof = false;

        auto tid = loop.RunEvery(5, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "cam2"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    got_bye = true;
                    SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                }
            }
            if (got_ack && !pushed_idr) {
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                                   MakeAnnexB({kSps, kPps, kIdr}), true);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                                   MakeAnnexB({{0x41, 0x9A, 0x22, 0x33}}), false);
                pushed_idr = true;
            }
            DrainTcp(fd, resp, eof);
            if (eof && got_bye && sm.ActiveStreamCount() == 0 && pool.FreeCount() == initial_ports) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_TRUE(resp.find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(eof);
        EXPECT_EQ(rtsp.idle_timeout_disconnects(), 1u);
        EXPECT_TRUE(got_bye);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_ports);
        ::close(fd);
    }

    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

struct ParsedRtspStream {
    std::vector<std::string> responses;
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> interleaved;
};

void ConsumeRtspClientStream(std::string& buf, ParsedRtspStream& out) {
    while (!buf.empty()) {
        if (buf[0] == '$') {
            uint8_t ch = 0;
            std::string_view payload;
            size_t consumed = 0;
            const auto st = gb28181::TryConsumeRtspInterleaved(buf, ch, payload, consumed);
            if (st != gb28181::RtspParseStatus::Complete) break;
            out.interleaved.emplace_back(
                ch, std::vector<uint8_t>(payload.begin(), payload.end()));
            buf.erase(0, consumed);
            continue;
        }
        const size_t hdr_end = buf.find("\r\n\r\n");
        if (hdr_end == std::string::npos) break;
        size_t content_len = 0;
        const std::string hdrs = buf.substr(0, hdr_end + 4);
        size_t pos = hdrs.find("Content-Length:");
        if (pos != std::string::npos) {
            size_t eol = hdrs.find("\r\n", pos);
            content_len = static_cast<size_t>(std::stoul(hdrs.substr(pos + 15, eol - (pos + 15))));
        }
        if (buf.size() < hdr_end + 4 + content_len) break;
        out.responses.push_back(buf.substr(0, hdr_end + 4 + content_len));
        buf.erase(0, hdr_end + 4 + content_len);
    }
}

std::string ExtractHeaderValue(const std::string& resp, const std::string& key) {
    const std::string needle = key + ":";
    size_t pos = resp.find(needle);
    if (pos == std::string::npos) return {};
    pos += needle.size();
    while (pos < resp.size() && (resp[pos] == ' ' || resp[pos] == '\t')) ++pos;
    const size_t eol = resp.find("\r\n", pos);
    return (eol == std::string::npos) ? resp.substr(pos) : resp.substr(pos, eol - pos);
}

std::string ExtractSessionId(const std::string& resp) {
    std::string s = ExtractHeaderValue(resp, "Session");
    const size_t semi = s.find(';');
    if (semi != std::string::npos) s.resize(semi);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

struct DepacketizedNalu {
    uint32_t ts_90k{0};
    bool marker{false};
    std::vector<uint8_t> data;
};

std::vector<DepacketizedNalu> DepacketizeRfc6184(const std::vector<std::vector<uint8_t>>& rtp_pkts) {
    std::vector<DepacketizedNalu> out;
    std::vector<uint8_t> fua_acc;
    bool in_fua = false;
    for (const auto& raw : rtp_pkts) {
        gb28181::RtpPacketView view;
        if (!gb28181::ParseRtpPacket(raw.data(), raw.size(), view) ||
            view.payload_type != 96u || view.payload_len == 0) {
            continue;
        }
        const uint8_t b0 = view.payload[0];
        const uint8_t nal_type = b0 & 0x1Fu;
        if (nal_type >= 1 && nal_type <= 23) {
            in_fua = false;
            fua_acc.clear();
            DepacketizedNalu n;
            n.ts_90k = view.timestamp;
            n.marker = view.marker;
            n.data.assign(view.payload, view.payload + view.payload_len);
            out.push_back(std::move(n));
        } else if (nal_type == 28 && view.payload_len >= 2) {
            const uint8_t fu_hdr = view.payload[1];
            const bool start = (fu_hdr & 0x80u) != 0;
            const bool end = (fu_hdr & 0x40u) != 0;
            const uint8_t orig_hdr = static_cast<uint8_t>((b0 & 0xE0u) | (fu_hdr & 0x1Fu));
            if (start) {
                fua_acc.clear();
                fua_acc.push_back(orig_hdr);
                fua_acc.insert(fua_acc.end(), view.payload + 2, view.payload + view.payload_len);
                in_fua = true;
            } else if (in_fua) {
                fua_acc.insert(fua_acc.end(), view.payload + 2, view.payload + view.payload_len);
            }
            if (end && in_fua) {
                DepacketizedNalu n;
                n.ts_90k = view.timestamp;
                n.marker = view.marker;
                n.data = std::move(fua_acc);
                out.push_back(std::move(n));
                in_fua = false;
            }
        }
    }
    return out;
}

void TestRtspTcpInterleavedPlayFuaRtcpAndErrors() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15150, 15170);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 80;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    std::vector<uint8_t> kLargeIdr(3000u);
    kLargeIdr[0] = 0x65;
    for (size_t i = 1; i < kLargeIdr.size(); ++i) {
        kLargeIdr[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    const std::vector<uint8_t> kP1 = {0x41, 0x9A, 0x11, 0x22, 0x33};
    const std::vector<uint8_t> kP2 = {0x41, 0x9A, 0x44, 0x55, 0x66};
    const std::vector<uint8_t> kP3 = {0x41, 0x9A, 0x77, 0x88, 0x99};

    int client_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(client_fd >= 0);

    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    SendAllTcp(client_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n\r\n");

    bool sent_200 = false;
    bool got_ack = false;
    bool pushed_initial = false;
    bool got_bye = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;
    std::string raw_buf;
    bool eof = false;
    ParsedRtspStream parsed;

    int step = 0;
    std::string session_id;
    bool pushed_live_p = false;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "cam3"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            } else if (msg.method == "BYE") {
                got_bye = true;
                SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
            }
        }
        if (got_ack && !pushed_initial) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps, kPps, kLargeIdr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({kP1}), false);
            pushed_initial = true;
        }
        DrainTcp(client_fd, raw_buf, eof);
        ConsumeRtspClientStream(raw_buf, parsed);

        if (step == 0 && parsed.responses.size() >= 1) {
            // 1) PLAY before SETUP -> 455; multicast SETUP -> 461; RECORD SETUP -> 461; PAUSE -> 501; valid SETUP -> 200
            SendAllTcp(client_fd,
                       "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 2\r\n\r\n"
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 3\r\nTransport: RTP/AVP;multicast\r\n\r\n"
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 4\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"RECORD\"\r\n\r\n"
                       "PAUSE " + base_uri + "/ RTSP/1.0\r\nCSeq: 5\r\n\r\n"
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 6\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            step = 1;
        } else if (step == 1 && parsed.responses.size() >= 6) {
            session_id = ExtractSessionId(parsed.responses[5]);
            EXPECT_TRUE(!session_id.empty());
            // Wrong Session -> 454, then valid PLAY -> 200
            SendAllTcp(client_fd,
                       "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 7\r\nSession: DEADBEEF\r\n\r\n"
                       "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 8\r\nSession: " + session_id + "\r\n\r\n");
            step = 2;
        } else if (step == 2 && parsed.responses.size() >= 8) {
            if (!pushed_live_p) {
                // Push P2 (flushes P1) and P3 (flushes P2) so P1 + P2 arrive live
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1080,
                                   MakeAnnexB({kP2}), false);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1120, 1120,
                                   MakeAnnexB({kP3}), false);
                pushed_live_p = true;
            }
            // Wait until we receive SPS + PPS + 3 FU-A fragments + P1 + P2 (at least 7 RTP packets on ch 0)
            size_t ch0_count = 0;
            for (const auto& item : parsed.interleaved) {
                if (item.first == 0) ++ch0_count;
            }
            if (ch0_count >= 7) {
                // Inject inbound '$' RTCP frame followed by GET_PARAMETER, then another '$' + TEARDOWN
                std::string rtcp_and_cmds;
                rtcp_and_cmds.push_back('$');
                rtcp_and_cmds.push_back(static_cast<char>(1));
                rtcp_and_cmds.push_back(0);
                rtcp_and_cmds.push_back(8);
                rtcp_and_cmds.append(8, '\x80');
                rtcp_and_cmds += "GET_PARAMETER " + base_uri + "/ RTSP/1.0\r\nCSeq: 9\r\nSession: " +
                                 session_id + "\r\n\r\n";
                rtcp_and_cmds.push_back('$');
                rtcp_and_cmds.push_back(static_cast<char>(1));
                rtcp_and_cmds.push_back(0);
                rtcp_and_cmds.push_back(4);
                rtcp_and_cmds.append(4, '\x81');
                rtcp_and_cmds += "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 10\r\nSession: " +
                                 session_id + "\r\n\r\n";
                SendAllTcp(client_fd, rtcp_and_cmds);
                step = 3;
            }
        } else if (step == 3 && parsed.responses.size() >= 10 && got_bye &&
                   sm.ActiveStreamCount() == 0 && pool.FreeCount() == initial_ports) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(2500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_EQ(parsed.responses.size(), 10u);
    if (parsed.responses.size() >= 10) {
        EXPECT_TRUE(parsed.responses[0].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[1].find("RTSP/1.0 455 ") == 0);
        EXPECT_TRUE(parsed.responses[2].find("RTSP/1.0 461 ") == 0);
        EXPECT_TRUE(parsed.responses[3].find("RTSP/1.0 461 ") == 0);
        EXPECT_TRUE(parsed.responses[4].find("RTSP/1.0 501 ") == 0);
        EXPECT_TRUE(parsed.responses[5].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[5].find("interleaved=0-1") != std::string::npos);
        EXPECT_TRUE(parsed.responses[5].find("ssrc=") != std::string::npos);
        EXPECT_TRUE(parsed.responses[6].find("RTSP/1.0 454 ") == 0);
        EXPECT_TRUE(parsed.responses[7].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[7].find("RTP-Info:") != std::string::npos);
        EXPECT_TRUE(parsed.responses[8].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[8].find("CSeq: 9\r\n") != std::string::npos);
        EXPECT_TRUE(parsed.responses[9].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[9].find("CSeq: 10\r\n") != std::string::npos);
    }

    std::vector<std::vector<uint8_t>> rtp_ch0;
    for (const auto& item : parsed.interleaved) {
        if (item.first == 0) {
            rtp_ch0.push_back(item.second);
        } else {
            EXPECT_EQ(item.first, 1);
            EXPECT_EQ(item.second.size(), 28u);
            if (item.second.size() >= 2u) {
                EXPECT_EQ(item.second[0], 0x80u);
                EXPECT_EQ(item.second[1], 0xC8u);
            }
        }
    }
    const auto nalus = DepacketizeRfc6184(rtp_ch0);
    EXPECT_TRUE(nalus.size() >= 5u);
    if (nalus.size() >= 5u) {
        EXPECT_TRUE(nalus[0].data == kSps && !nalus[0].marker);
        EXPECT_TRUE(nalus[1].data == kPps && !nalus[1].marker);
        EXPECT_TRUE(nalus[2].data == kLargeIdr && nalus[2].marker);
        EXPECT_EQ(nalus[2].ts_90k, 90000u);
        EXPECT_TRUE(nalus[3].data == kP1 && nalus[3].marker);
        EXPECT_EQ(nalus[3].ts_90k, 93600u);
        EXPECT_TRUE(nalus[4].data == kP2 && nalus[4].marker);
        EXPECT_EQ(nalus[4].ts_90k, 97200u);
    }

    EXPECT_TRUE(got_bye);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(pool.FreeCount(), initial_ports);

    ::close(client_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestRtspTcpSlowClientIsolation() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15180, 15200);
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 500;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    rcfg.slow_client_max_bytes = 32u * 1024u;
    rcfg.max_write_bytes_per_tick = 4096u;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};

    int fast_fd = CreateNonBlockingTcpClient(rtsp.local_port(), 256 * 1024);
    int slow_fd = CreateNonBlockingTcpClient(rtsp.local_port(), 4096);
    EXPECT_TRUE(fast_fd >= 0);
    EXPECT_TRUE(slow_fd >= 0);

    SendAllTcp(fast_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
    SendAllTcp(slow_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    bool sent_200 = false;
    bool got_ack = false;
    bool pushed_init = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;

    std::string fast_buf, slow_buf;
    bool fast_eof = false, slow_eof = false;
    ParsedRtspStream fast_parsed, slow_parsed;
    int fast_stage = 0, slow_stage = 0;
    int pushed_burst = 0;
    int target_burst = 0;
    constexpr int kMaxBurstFrames = 1200;

    EXPECT_TRUE(loop.AddFd(fast_fd, EPOLLIN, [&](uint32_t) {
        DrainTcp(fast_fd, fast_buf, fast_eof);
        ConsumeRtspClientStream(fast_buf, fast_parsed);
    }));

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "cam4"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            }
        }
        if (got_ack && !pushed_init) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({{0x41, 0x9A, 0x01}}), false);
            pushed_init = true;
        }

        DrainTcp(fast_fd, fast_buf, fast_eof);
        ConsumeRtspClientStream(fast_buf, fast_parsed);

        if (slow_stage < 3) {
            DrainTcp(slow_fd, slow_buf, slow_eof);
            ConsumeRtspClientStream(slow_buf, slow_parsed);
        }

        if (fast_stage == 0 && fast_parsed.responses.size() >= 1) {
            SendAllTcp(fast_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            fast_stage = 1;
        } else if (fast_stage == 1 && fast_parsed.responses.size() >= 2) {
            const std::string sid = ExtractSessionId(fast_parsed.responses[1]);
            SendAllTcp(fast_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + sid + "\r\n\r\n");
            fast_stage = 2;
        } else if (fast_stage == 2 && fast_parsed.responses.size() >= 3) {
            fast_stage = 3;
        }

        if (slow_stage == 0 && slow_parsed.responses.size() >= 1) {
            SendAllTcp(slow_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            slow_stage = 1;
        } else if (slow_stage == 1 && slow_parsed.responses.size() >= 2) {
            const std::string sid = ExtractSessionId(slow_parsed.responses[1]);
            SendAllTcp(slow_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + sid + "\r\n\r\n");
            slow_stage = 2;
        } else if (slow_stage == 2 && slow_parsed.responses.size() >= 3) {
            slow_stage = 3; // Stop reading from slow_fd from now on!
        }

        if (target_burst == 0 && rtsp.slow_client_disconnects() >= 1u) {
            target_burst = std::min(kMaxBurstFrames, pushed_burst + 6);
        }
        const int limit = (target_burst > 0) ? target_burst : kMaxBurstFrames;

        if (fast_stage == 3 && slow_stage == 3 && pushed_burst < limit) {
            std::vector<uint8_t> big_p(6000u, static_cast<uint8_t>(0x30 + (pushed_burst & 0x3F)));
            big_p[0] = 0x41;
            big_p[1] = 0x9A;
            const int64_t ts = 1080 + static_cast<int64_t>(pushed_burst) * 40;
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ts, ts,
                               MakeAnnexB({big_p}), false);
            ++pushed_burst;
        }

        if (target_burst > 0 && pushed_burst == target_burst) {
            std::vector<std::vector<uint8_t>> fast_pkts;
            for (const auto& item : fast_parsed.interleaved) {
                if (item.first == 0) fast_pkts.push_back(item.second);
            }
            const auto nalus = DepacketizeRfc6184(fast_pkts);
            // Expect SPS + PPS + IDR + init P + (target_burst - 1) flushed burst P frames
            if (nalus.size() >= static_cast<size_t>(3 + target_burst)) {
                loop.Quit();
            }
        }
    });
    auto guard = loop.RunAfter(4000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);
    loop.DelFd(fast_fd);

    EXPECT_EQ(rtsp.slow_client_disconnects(), 1u);
    EXPECT_EQ(rtsp.active_connection_count(), 1u);
    EXPECT_TRUE(target_burst > 0);
    EXPECT_TRUE(!fast_eof);

    std::vector<std::vector<uint8_t>> fast_pkts;
    for (const auto& item : fast_parsed.interleaved) {
        if (item.first == 0) fast_pkts.push_back(item.second);
    }
    const auto nalus = DepacketizeRfc6184(fast_pkts);
    EXPECT_TRUE(nalus.size() >= static_cast<size_t>(3 + target_burst));

    ::close(fast_fd);
    ::close(slow_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

void TestRtspUdpUnicastKeepaliveAndTimeout() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15210, 15230);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 80;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    rcfg.udp_session_timeout_ms = 220;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    uint16_t client_udp_port = 0;
    int client_udp_fd = CreateUdpSocket(client_udp_port);
    EXPECT_TRUE(client_udp_fd >= 0);

    int client_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(client_fd >= 0);
    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    SendAllTcp(client_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};
    const std::vector<uint8_t> kPKeep = {0x41, 0x9A, 0xAA, 0xBB};

    bool sent_200 = false;
    bool got_ack = false;
    bool pushed_init = false;
    bool got_bye = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;

    std::string raw_buf;
    bool eof = false;
    ParsedRtspStream parsed;
    std::vector<std::vector<uint8_t>> udp_rtp_pkts;
    int step = 0;
    std::string session_id;
    uint64_t play_ms = 0;
    bool sent_keepalive = false;
    bool pushed_after_keepalive = false;
    size_t pkts_before_keepalive = 0;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "cam5"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            } else if (msg.method == "BYE") {
                got_bye = true;
                SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
            }
        }
        if (got_ack && !pushed_init) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({{0x41, 0x9A, 0x01}}), false);
            pushed_init = true;
        }

        // Drain UDP RTP packets on client_udp_fd
        uint8_t ubuf[2048];
        for (;;) {
            ssize_t n = ::recvfrom(client_udp_fd, ubuf, sizeof(ubuf), 0, nullptr, nullptr);
            if (n <= 0) break;
            udp_rtp_pkts.emplace_back(ubuf, ubuf + n);
        }

        DrainTcp(client_fd, raw_buf, eof);
        ConsumeRtspClientStream(raw_buf, parsed);

        if (step == 0 && parsed.responses.size() >= 1) {
            SendAllTcp(client_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                       "Transport: RTP/AVP;unicast;client_port=" +
                           std::to_string(client_udp_port) + "-" + std::to_string(client_udp_port + 1) +
                           "\r\n\r\n");
            step = 1;
        } else if (step == 1 && parsed.responses.size() >= 2) {
            session_id = ExtractSessionId(parsed.responses[1]);
            SendAllTcp(client_fd,
                       "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + session_id + "\r\n\r\n");
            step = 2;
        } else if (step == 2 && parsed.responses.size() >= 3) {
            play_ms = gb28181::EventLoop::NowMs();
            // UDP skips pending_gop_ burst and starts cleanly on the next live IDR.
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1050, 1050,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1060, 1060,
                               MakeAnnexB({{0x41, 0x9A, 0x02}}), false);
            step = 3;
        } else if (step == 3) {
            const uint64_t elapsed = gb28181::EventLoop::NowMs() - play_ms;
            if (!sent_keepalive && elapsed >= 120u) {
                pkts_before_keepalive = udp_rtp_pkts.size();
                SendAllTcp(client_fd,
                           "GET_PARAMETER " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " +
                               session_id + "\r\n\r\n");
                sent_keepalive = true;
            }
            if (sent_keepalive && !pushed_after_keepalive && elapsed >= 250u) {
                // Past initial 220ms timeout -> keepalive kept session alive! Push another frame.
                EXPECT_EQ(rtsp.udp_timeout_disconnects(), 0u);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1080,
                                   MakeAnnexB({kPKeep}), false);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1120, 1120,
                                   MakeAnnexB({{0x41, 0x9A, 0xCC}}), false);
                pushed_after_keepalive = true;
            }
            if (pushed_after_keepalive && got_bye && sm.ActiveStreamCount() == 0 &&
                pool.FreeCount() == initial_ports) {
                loop.Quit();
            }
        }
    });
    auto guard = loop.RunAfter(2500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_TRUE(parsed.responses.size() >= 4u);
    if (parsed.responses.size() >= 4u) {
        EXPECT_TRUE(parsed.responses[1].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[1].find("server_port=") != std::string::npos);
        EXPECT_TRUE(parsed.responses[1].find(";timeout=") != std::string::npos);
        EXPECT_TRUE(parsed.responses[2].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[3].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(parsed.responses[3].find("CSeq: 4\r\n") != std::string::npos);
    }

    EXPECT_TRUE(pkts_before_keepalive >= 3u);
    EXPECT_TRUE(udp_rtp_pkts.size() > pkts_before_keepalive);
    const auto nalus = DepacketizeRfc6184(udp_rtp_pkts);
    bool saw_keep_p = false;
    for (const auto& n : nalus) {
        if (n.data == kPKeep) saw_keep_p = true;
    }
    EXPECT_TRUE(saw_keep_p);

    EXPECT_EQ(rtsp.udp_timeout_disconnects(), 1u);
    EXPECT_TRUE(got_bye);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(pool.FreeCount(), initial_ports);

    ::close(client_udp_fd);
    ::close(client_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

uint16_t PickFreeTcpPort() {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    uint16_t port = 0;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    ::close(fd);
    return port;
}

void TestGatewayAppRtspDisableAndPortConflictFailFast() {
    gb28181::EventLoop loop;

    // 1) rtsp_port = 0 disables RTSP server cleanly
    {
        gb28181::GatewayConfig cfg;
        cfg.sip_ip = "127.0.0.1";
        cfg.sip_port = 0;
        cfg.http_port = 0;
        cfg.rtsp_port = 0;
        cfg.public_ip = "127.0.0.1";
        cfg.password = "";
        cfg.rtp_port_min = 15240;
        cfg.rtp_port_max = 15250;
        gb28181::GatewayApp app(loop, cfg);
        std::string err;
        EXPECT_TRUE(app.Start(&err));
        EXPECT_TRUE(app.sip_port() > 0);
        EXPECT_TRUE(app.http_port() > 0);
        EXPECT_EQ(app.rtsp_port(), 0);
        app.Stop();
    }

    // 2) Occupied rtsp_port triggers fail-fast and rolls back already-started SIP/HTTP servers
    {
        int busy_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        EXPECT_TRUE(busy_fd >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(0);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        EXPECT_EQ(::bind(busy_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        EXPECT_EQ(::listen(busy_fd, 4), 0);
        socklen_t len = sizeof(addr);
        EXPECT_EQ(::getsockname(busy_fd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
        const uint16_t busy_port = ntohs(addr.sin_port);

        gb28181::GatewayConfig cfg;
        cfg.sip_ip = "127.0.0.1";
        cfg.sip_port = 0;
        cfg.http_port = 0;
        cfg.rtsp_port = busy_port;
        cfg.public_ip = "127.0.0.1";
        cfg.password = "";
        cfg.rtp_port_min = 15240;
        cfg.rtp_port_max = 15250;
        gb28181::GatewayApp app(loop, cfg);
        std::string err;
        EXPECT_TRUE(!app.Start(&err));
        EXPECT_TRUE(!err.empty());
        EXPECT_EQ(app.sip_port(), 0);
        EXPECT_EQ(app.http_port(), 0);
        EXPECT_EQ(app.rtsp_port(), 0);
        ::close(busy_fd);
    }

    // 3) Valid non-zero rtsp_port starts and stops cleanly
    {
        const uint16_t free_port = PickFreeTcpPort();
        EXPECT_TRUE(free_port > 0);
        gb28181::GatewayConfig cfg;
        cfg.sip_ip = "127.0.0.1";
        cfg.sip_port = 0;
        cfg.http_port = 0;
        cfg.rtsp_port = free_port;
        cfg.public_ip = "127.0.0.1";
        cfg.password = "";
        cfg.rtp_port_min = 15240;
        cfg.rtp_port_max = 15250;
        gb28181::GatewayApp app(loop, cfg);
        std::string err;
        EXPECT_TRUE(app.Start(&err));
        EXPECT_EQ(app.rtsp_port(), free_port);
        app.Stop();
        EXPECT_EQ(app.rtsp_port(), 0);
    }
}

void TestMultiProtocolConcurrentShareSingleInviteAndTeardown() {
    gb28181::EventLoop loop;
    const uint16_t rtsp_port = PickFreeTcpPort();
    EXPECT_TRUE(rtsp_port > 0);

    gb28181::GatewayConfig cfg;
    cfg.sip_ip = "127.0.0.1";
    cfg.sip_port = 0;
    cfg.http_port = 0;
    cfg.rtsp_port = rtsp_port;
    cfg.rtsp_udp_session_timeout_ms = 5000;
    cfg.public_ip = "127.0.0.1";
    cfg.password = "";
    cfg.rtp_port_min = 15260;
    cfg.rtp_port_max = 15280;
    cfg.invite_timeout_ms = 2000;
    cfg.upstream_timeout_ms = 3000;
    cfg.idle_timeout_ms = 100;

    gb28181::GatewayApp app(loop, cfg);
    std::string err;
    EXPECT_TRUE(app.Start(&err));
    const size_t initial_ports = app.available_rtp_ports();

    constexpr const char* kNvr = "34020000001180000001";
    constexpr const char* kCh1 = "34020000001320000101";

    uint16_t nvr_port = 0;
    int nvr_fd = CreateUdpSocket(nvr_port);
    EXPECT_TRUE(nvr_fd >= 0);

    // Register NVR and answer Catalog query with kCh1 ON
    EXPECT_TRUE(SendUdpStr(nvr_fd, app.sip_port(), MakeRegisterRequest(kNvr, nvr_port, app.sip_port())));
    bool nvr_registered = false;
    bool nvr_catalog_acked = false;
    auto reg_tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(nvr_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg)) continue;
            if (!msg.is_request && msg.status_code == 200) {
                const auto cseq_h = msg.GetHeader("cseq");
                if (cseq_h.has_value() && cseq_h->find("REGISTER") != std::string_view::npos) {
                    nvr_registered = true;
                } else if (cseq_h.has_value() && cseq_h->find("MESSAGE") != std::string_view::npos) {
                    nvr_catalog_acked = true;
                }
            } else if (msg.is_request && msg.method == "MESSAGE") {
                SendUdpStr(nvr_fd, app.sip_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                auto sn_pos = msg.body.find("<SN>");
                auto sn_end = msg.body.find("</SN>");
                uint32_t sn = 1;
                if (sn_pos != std::string::npos && sn_end != std::string::npos && sn_end > sn_pos + 4) {
                    sn = static_cast<uint32_t>(std::stoul(msg.body.substr(sn_pos + 4, sn_end - sn_pos - 4)));
                }
                const std::string xml =
                    "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
                    "<Response><CmdType>Catalog</CmdType><SN>" + std::to_string(sn) + "</SN>"
                    "<DeviceID>" + std::string(kNvr) + "</DeviceID>"
                    "<SumNum>1</SumNum><DeviceList Num=\"1\">"
                    "<Item><DeviceID>" + std::string(kCh1) + "</DeviceID><Name>Cam1</Name><Status>ON</Status></Item>"
                    "</DeviceList></Response>";
                SendUdpStr(nvr_fd, app.sip_port(), MakeCatalogNotify(kNvr, nvr_port, app.sip_port(), sn, xml));
            }
        }
        if (nvr_registered && nvr_catalog_acked) loop.Quit();
    });
    auto reg_guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(reg_tid);
    loop.CancelTimer(reg_guard);
    EXPECT_TRUE(nvr_registered && nvr_catalog_acked);

    // Connect 3 concurrent viewers on kCh1: HTTP-FLV + RTSP(TCP) + RTSP(UDP)
    int flv_fd = CreateNonBlockingTcpClient(app.http_port());
    int tcp_fd = CreateNonBlockingTcpClient(app.rtsp_port());
    int udp_ctrl_fd = CreateNonBlockingTcpClient(app.rtsp_port());
    uint16_t udp_client_port = 0;
    int udp_media_fd = CreateUdpSocket(udp_client_port);
    EXPECT_TRUE(flv_fd >= 0 && tcp_fd >= 0 && udp_ctrl_fd >= 0 && udp_media_fd >= 0);

    const std::string rtsp_uri =
        "rtsp://127.0.0.1:" + std::to_string(app.rtsp_port()) + "/live/" + kCh1;
    SendAllTcp(flv_fd, std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
    SendAllTcp(tcp_fd, "DESCRIBE " + rtsp_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
    SendAllTcp(udp_ctrl_fd, "DESCRIBE " + rtsp_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};
    const std::vector<uint8_t> kPAfterFlv = {0x41, 0x9A, 0xD1, 0xD2};
    const std::vector<uint8_t> kPAfterTcp = {0x41, 0x9A, 0xE1, 0xE2};

    int invite_count = 0;
    int bye_count = 0;
    bool got_ack = false;
    bool pushed_init = false;
    uint16_t gw_rtp_port = 0;
    uint32_t gw_ssrc = 0;
    uint16_t rtp_seq = 1;

    std::string flv_raw, tcp_raw, udp_ctrl_raw, api_raw;
    bool flv_eof = false, tcp_eof = false, udp_ctrl_eof = false, api_eof = false;
    ParsedRtspStream tcp_parsed, udp_parsed;
    std::vector<std::vector<uint8_t>> udp_pkts;
    int tcp_stage = 0, udp_stage = 0;
    std::string tcp_sid, udp_sid;

    int api_fd = -1;
    int phase = 0; // 0: all 3 playing, 1: flv closed wait >idle, 2: tcp torn down wait >idle, 3: udp torn down -> BYE
    uint64_t phase_ts = 0;
    bool bye_before_all_left = false;
    bool checked_api = false;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(nvr_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE") {
                ++invite_count;
                if (invite_count == 1) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kCh1, "127.0.0.1", nvr_port, gw_ssrc);
                        SendUdpStr(nvr_fd, app.sip_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "nvr1"));
                    }
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            } else if (msg.method == "BYE") {
                ++bye_count;
                if (phase < 3) bye_before_all_left = true;
                SendUdpStr(nvr_fd, app.sip_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
            }
        }
        if (got_ack && !pushed_init) {
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({{0x41, 0x9A, 0x01}}), false);
            pushed_init = true;
        }

        if (flv_fd >= 0) DrainTcp(flv_fd, flv_raw, flv_eof);
        if (tcp_fd >= 0) {
            DrainTcp(tcp_fd, tcp_raw, tcp_eof);
            ConsumeRtspClientStream(tcp_raw, tcp_parsed);
        }
        if (udp_ctrl_fd >= 0) {
            DrainTcp(udp_ctrl_fd, udp_ctrl_raw, udp_ctrl_eof);
            ConsumeRtspClientStream(udp_ctrl_raw, udp_parsed);
        }
        uint8_t ubuf[2048];
        for (;;) {
            ssize_t n = ::recvfrom(udp_media_fd, ubuf, sizeof(ubuf), 0, nullptr, nullptr);
            if (n <= 0) break;
            udp_pkts.emplace_back(ubuf, ubuf + n);
        }
        if (api_fd >= 0) DrainTcp(api_fd, api_raw, api_eof);

        if (tcp_stage == 0 && tcp_parsed.responses.size() >= 1) {
            SendAllTcp(tcp_fd,
                       "SETUP " + rtsp_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            tcp_stage = 1;
        } else if (tcp_stage == 1 && tcp_parsed.responses.size() >= 2) {
            tcp_sid = ExtractSessionId(tcp_parsed.responses[1]);
            SendAllTcp(tcp_fd, "PLAY " + rtsp_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + tcp_sid + "\r\n\r\n");
            tcp_stage = 2;
        } else if (tcp_stage == 2 && tcp_parsed.responses.size() >= 3) {
            tcp_stage = 3;
        }

        if (udp_stage == 0 && udp_parsed.responses.size() >= 1) {
            SendAllTcp(udp_ctrl_fd,
                       "SETUP " + rtsp_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP;unicast;client_port=" +
                           std::to_string(udp_client_port) + "-" + std::to_string(udp_client_port + 1) + "\r\n\r\n");
            udp_stage = 1;
        } else if (udp_stage == 1 && udp_parsed.responses.size() >= 2) {
            udp_sid = ExtractSessionId(udp_parsed.responses[1]);
            SendAllTcp(udp_ctrl_fd, "PLAY " + rtsp_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + udp_sid + "\r\n\r\n");
            udp_stage = 2;
        } else if (udp_stage == 2 && udp_parsed.responses.size() >= 3) {
            // UDP skips pending_gop_ burst and starts cleanly on the next live IDR.
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1080,
                               MakeAnnexB({kSps, kPps, kIdr}), true);
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1120, 1120,
                               MakeAnnexB({{0x41, 0x9A, 0x04}}), false);
            udp_stage = 3;
        }

        if (phase == 0 && tcp_stage == 3 && udp_stage == 3 &&
            flv_raw.find("FLV\x01") != std::string::npos &&
            tcp_parsed.interleaved.size() >= 3u && udp_pkts.size() >= 3u) {
            if (!checked_api) {
                checked_api = true;
                api_fd = CreateNonBlockingTcpClient(app.http_port());
                SendAllTcp(api_fd, "GET /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n");
            }
            if (api_eof && !api_raw.empty()) {
                ::close(api_fd);
                api_fd = -1;
                EXPECT_EQ(app.available_rtp_ports(), initial_ports - 1u);
                // Close HTTP-FLV first; 2 RTSP sinks remain -> must NOT BYE
                ::close(flv_fd);
                flv_fd = -1;
                phase = 1;
                phase_ts = gb28181::EventLoop::NowMs();
            }
        } else if (phase == 1 && gb28181::EventLoop::NowMs() - phase_ts >= 130u) {
            // Push frame after FLV closed (> idle_timeout_ms=100) and verify RTSP TCP + UDP still alive
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1200, 1200,
                               MakeAnnexB({kPAfterFlv}), false);
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1240, 1240,
                               MakeAnnexB({{0x41, 0x9A, 0x02}}), false);
            SendAllTcp(tcp_fd,
                       "TEARDOWN " + rtsp_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + tcp_sid + "\r\n\r\n");
            phase = 2;
            phase_ts = gb28181::EventLoop::NowMs();
        } else if (phase == 2 && gb28181::EventLoop::NowMs() - phase_ts >= 130u) {
            // Push frame after RTSP TCP closed (> idle_timeout_ms=100) and verify RTSP UDP still alive
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1400, 1400,
                               MakeAnnexB({kPAfterTcp}), false);
            SendPsFrameOverRtp(nvr_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1440, 1440,
                               MakeAnnexB({{0x41, 0x9A, 0x03}}), false);
            phase = 3;
            phase_ts = gb28181::EventLoop::NowMs();
        } else if (phase == 3 && gb28181::EventLoop::NowMs() - phase_ts >= 30u) {
            // Tear down final RTSP UDP viewer -> stream enters IdleWait -> BYE + port 100% reclaimed
            SendAllTcp(udp_ctrl_fd,
                       "TEARDOWN " + rtsp_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + udp_sid + "\r\n\r\n");
            phase = 4;
        } else if (phase == 4 && bye_count >= 1 && app.active_stream_count() == 0 &&
                   app.available_rtp_ports() == initial_ports) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(3000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_EQ(invite_count, 1);
    EXPECT_TRUE(!bye_before_all_left);
    EXPECT_EQ(bye_count, 1);
    EXPECT_EQ(app.active_stream_count(), 0u);
    EXPECT_EQ(app.available_rtp_ports(), initial_ports);
    EXPECT_TRUE(api_raw.find("\"sinks\":3") != std::string::npos);
    EXPECT_TRUE(api_raw.find(std::string("\"channel_id\":\"") + kCh1 + "\"") != std::string::npos);
    EXPECT_TRUE(flv_raw.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(flv_raw.find("FLV\x01") != std::string::npos);

    std::vector<std::vector<uint8_t>> tcp_pkts;
    for (const auto& item : tcp_parsed.interleaved) {
        if (item.first == 0) tcp_pkts.push_back(item.second);
    }
    const auto tcp_nalus = DepacketizeRfc6184(tcp_pkts);
    const auto udp_nalus = DepacketizeRfc6184(udp_pkts);
    bool tcp_saw_idr = false, tcp_saw_after_flv = false;
    for (const auto& n : tcp_nalus) {
        if (n.data == kIdr) tcp_saw_idr = true;
        if (n.data == kPAfterFlv) tcp_saw_after_flv = true;
    }
    bool udp_saw_idr = false, udp_saw_after_flv = false, udp_saw_after_tcp = false;
    for (const auto& n : udp_nalus) {
        if (n.data == kIdr) udp_saw_idr = true;
        if (n.data == kPAfterFlv) udp_saw_after_flv = true;
        if (n.data == kPAfterTcp) udp_saw_after_tcp = true;
    }
    EXPECT_TRUE(tcp_saw_idr && tcp_saw_after_flv);
    EXPECT_TRUE(udp_saw_idr && udp_saw_after_flv && udp_saw_after_tcp);

    if (api_fd >= 0) ::close(api_fd);
    if (flv_fd >= 0) ::close(flv_fd);
    if (tcp_fd >= 0) ::close(tcp_fd);
    if (udp_ctrl_fd >= 0) ::close(udp_ctrl_fd);
    ::close(udp_media_fd);

    // Verify abrupt app.Stop() while HTTP-FLV + RTSP clients are active tears down in order with 0 leaks.
    {
        int s_flv = CreateNonBlockingTcpClient(app.http_port());
        int s_rtsp = CreateNonBlockingTcpClient(app.rtsp_port());
        EXPECT_TRUE(s_flv >= 0 && s_rtsp >= 0);
        SendAllTcp(s_flv, std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        SendAllTcp(s_rtsp, "DESCRIBE " + rtsp_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
        auto wait_tid = loop.RunEvery(5, [&]() {
            if (app.active_stream_count() == 1u) loop.Quit();
        });
        auto wait_guard = loop.RunAfter(500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(wait_tid);
        loop.CancelTimer(wait_guard);
        EXPECT_EQ(app.active_stream_count(), 1u);
        app.Stop();
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.http_port(), 0);
        EXPECT_EQ(app.rtsp_port(), 0);
        EXPECT_EQ(app.sip_port(), 0);
        ::close(s_flv);
        ::close(s_rtsp);
    }

    ::close(nvr_fd);
}

// Regression test for Blocker #2:
//  (a) UDP skips pending_gop_ burst on PLAY and waits for next live IDR;
//  (b) pending_gop_ byte cap prevents PLAY from self-killing healthy TCP clients;
//  (c) mid-stream SPS/PPS change clears pending_gop_ so stale IDR is never paired with new SPS/PPS.
void TestBlocker2UdpSkipsPendingGopAndPendingGopCapAndSpsChange() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15300, 15320);
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 500;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    // slow_client_max_bytes = 20KB -> MaxPendingGopBytes = 10KB.
    rcfg.slow_client_max_bytes = 20u * 1024u;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    const std::vector<uint8_t> kSps1 = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps1 = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kSps2 = {0x67, 0x64, 0x00, 0x28};
    const std::vector<uint8_t> kPps2 = {0x68, 0xEE, 0x3C, 0x80};
    const std::vector<uint8_t> kIdr1 = {0x65, 0x88, 0x01, 0x01, 0x01};
    const std::vector<uint8_t> kIdr2 = {0x65, 0x88, 0x02, 0x02, 0x02};
    const std::vector<uint8_t> kIdr3 = {0x65, 0x88, 0x03, 0x03, 0x03};
    const std::vector<uint8_t> kPreP = {0x41, 0x9A, 0xFE, 0xFD};

    // Subcase A: UDP skips pending_gop_ on PLAY, ignores pre-IDR P, starts on live kIdr2.
    uint16_t udp_port = 0;
    int udp_media_fd = CreateUdpSocket(udp_port);
    int udp_ctrl_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    // Subcase B: TCP client stays in Described while >10KB GOP overflows pending_gop_ cap.
    int cap_tcp_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(udp_media_fd >= 0 && udp_ctrl_fd >= 0 && cap_tcp_fd >= 0);

    SendAllTcp(udp_ctrl_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
    SendAllTcp(cap_tcp_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    bool sent_200 = false, got_ack = false, pushed_init = false;
    uint16_t gw_rtp_port = 0, rtp_seq = 1;
    uint32_t gw_ssrc = 0;

    std::string udp_raw, cap_raw;
    bool udp_eof = false, cap_eof = false;
    ParsedRtspStream udp_parsed, cap_parsed;
    std::vector<std::vector<uint8_t>> udp_pkts;
    size_t udp_pkts_before_live_idr = 999u;
    int stage = 0;
    uint64_t stage_ts = 0;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE" && !sent_200) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "b2"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            }
        }
        if (got_ack && !pushed_init) {
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                               MakeAnnexB({kSps1, kPps1, kIdr1}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                               MakeAnnexB({{0x41, 0x9A, 0x01}}), false);
            pushed_init = true;
        }

        uint8_t ubuf[2048];
        for (;;) {
            ssize_t n = ::recvfrom(udp_media_fd, ubuf, sizeof(ubuf), 0, nullptr, nullptr);
            if (n <= 0) break;
            udp_pkts.emplace_back(ubuf, ubuf + n);
        }
        DrainTcp(udp_ctrl_fd, udp_raw, udp_eof);
        ConsumeRtspClientStream(udp_raw, udp_parsed);
        DrainTcp(cap_tcp_fd, cap_raw, cap_eof);
        ConsumeRtspClientStream(cap_raw, cap_parsed);

        if (stage == 0 && udp_parsed.responses.size() >= 1 && cap_parsed.responses.size() >= 1) {
            // Overflow cap_tcp_fd's pending_gop_ (>10KB) with two 7KB P-frames while still Described.
            std::vector<uint8_t> big_p(7000u, 0x55u);
            big_p[0] = 0x41;
            big_p[1] = 0x9A;
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, 1080,
                               MakeAnnexB({big_p}), false);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1120, 1120,
                               MakeAnnexB({big_p}), false);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1160, 1160,
                               MakeAnnexB({{0x41, 0x9A, 0x02}}), false);
            SendAllTcp(udp_ctrl_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP;unicast;client_port=" +
                           std::to_string(udp_port) + "-" + std::to_string(udp_port + 1) + "\r\n\r\n");
            SendAllTcp(cap_tcp_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            stage = 1;
        } else if (stage == 1 && udp_parsed.responses.size() >= 2 && cap_parsed.responses.size() >= 2) {
            const std::string udp_sid = ExtractSessionId(udp_parsed.responses[1]);
            const std::string cap_sid = ExtractSessionId(cap_parsed.responses[1]);
            SendAllTcp(udp_ctrl_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + udp_sid + "\r\n\r\n");
            SendAllTcp(cap_tcp_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + cap_sid + "\r\n\r\n");
            stage = 2;
        } else if (stage == 2 && udp_parsed.responses.size() >= 3 && cap_parsed.responses.size() >= 3) {
            // Send a pre-IDR P-frame: both UDP (skips pending_gop_) and cap_tcp_fd (capped) must ignore it.
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1200, 1200,
                               MakeAnnexB({kPreP}), false);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1240, 1240,
                               MakeAnnexB({{0x41, 0x9A, 0x03}}), false);
            stage_ts = gb28181::EventLoop::NowMs();
            stage = 3;
        } else if (stage == 3 && gb28181::EventLoop::NowMs() - stage_ts >= 40u) {
            udp_pkts_before_live_idr = udp_pkts.size();
            EXPECT_EQ(cap_parsed.interleaved.size(), 0u);
            // Now push live kIdr2 -> both UDP and cap_tcp_fd receive it cleanly!
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1280, 1280,
                               MakeAnnexB({kSps1, kPps1, kIdr2}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1320, 1320,
                               MakeAnnexB({{0x41, 0x9A, 0x04}}), false);
            stage = 4;
        } else if (stage == 4 && udp_pkts.size() >= 3u && cap_parsed.interleaved.size() >= 3u) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_EQ(udp_pkts_before_live_idr, 0u);
    EXPECT_EQ(rtsp.slow_client_disconnects(), 0u);
    EXPECT_TRUE(!cap_eof);
    // UDP PLAY RTP-Info must not fabricate rtptime=0 when skipping pending_gop_.
    EXPECT_TRUE(udp_parsed.responses.size() >= 3u &&
                udp_parsed.responses[2].find("rtptime=") == std::string::npos);

    const auto udp_nalus = DepacketizeRfc6184(udp_pkts);
    bool udp_saw_idr1 = false, udp_saw_prep = false, udp_saw_idr2 = false;
    for (const auto& n : udp_nalus) {
        if (n.data == kIdr1) udp_saw_idr1 = true;
        if (n.data == kPreP) udp_saw_prep = true;
        if (n.data == kIdr2) udp_saw_idr2 = true;
    }
    EXPECT_TRUE(!udp_saw_idr1 && !udp_saw_prep && udp_saw_idr2);

    std::vector<std::vector<uint8_t>> cap_pkts;
    for (const auto& item : cap_parsed.interleaved) {
        if (item.first == 0) cap_pkts.push_back(item.second);
    }
    const auto cap_nalus = DepacketizeRfc6184(cap_pkts);
    bool cap_saw_idr1 = false, cap_saw_idr2 = false;
    for (const auto& n : cap_nalus) {
        if (n.data == kIdr1) cap_saw_idr1 = true;
        if (n.data == kIdr2) cap_saw_idr2 = true;
    }
    EXPECT_TRUE(!cap_saw_idr1 && cap_saw_idr2);

    // Subcase C: Mid-stream SPS/PPS change while in Described clears pending_gop_.
    int sps_tcp_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    EXPECT_TRUE(sps_tcp_fd >= 0);
    SendAllTcp(sps_tcp_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    std::string sps_raw;
    bool sps_eof = false;
    ParsedRtspStream sps_parsed;
    int s_stage = 0;
    uint64_t s_ts = 0;
    auto tid2 = loop.RunEvery(5, [&]() {
        DrainTcp(sps_tcp_fd, sps_raw, sps_eof);
        ConsumeRtspClientStream(sps_raw, sps_parsed);
        if (s_stage == 0 && sps_parsed.responses.size() >= 1) {
            // Stream currently has kSps1/kPps1 + kIdr2 in sps_tcp_fd's pending_gop_.
            // Trigger mid-stream parameter set change (kSps2/kPps2 + P-frame, no new IDR yet).
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1360, 1360,
                               MakeAnnexB({kSps2, kPps2, {0x41, 0x9A, 0x05}}), false);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1400, 1400,
                               MakeAnnexB({{0x41, 0x9A, 0x06}}), false);
            s_ts = gb28181::EventLoop::NowMs();
            s_stage = 1;
        } else if (s_stage == 1 && gb28181::EventLoop::NowMs() - s_ts >= 30u) {
            SendAllTcp(sps_tcp_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            s_stage = 2;
        } else if (s_stage == 2 && sps_parsed.responses.size() >= 2) {
            const std::string sid = ExtractSessionId(sps_parsed.responses[1]);
            SendAllTcp(sps_tcp_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + sid + "\r\n\r\n");
            s_stage = 3;
        } else if (s_stage == 3 && sps_parsed.responses.size() >= 3) {
            s_ts = gb28181::EventLoop::NowMs();
            s_stage = 4;
        } else if (s_stage == 4 && gb28181::EventLoop::NowMs() - s_ts >= 30u) {
            // Old kIdr2 must NOT have been replayed under kSps2/kPps2!
            EXPECT_EQ(sps_parsed.interleaved.size(), 0u);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1440, 1440,
                               MakeAnnexB({kSps2, kPps2, kIdr3}), true);
            SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1480, 1480,
                               MakeAnnexB({{0x41, 0x9A, 0x07}}), false);
            s_stage = 5;
        } else if (s_stage == 5 && sps_parsed.interleaved.size() >= 3u) {
            loop.Quit();
        }
    });
    auto guard2 = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid2);
    loop.CancelTimer(guard2);

    std::vector<std::vector<uint8_t>> sps_pkts;
    for (const auto& item : sps_parsed.interleaved) {
        if (item.first == 0) sps_pkts.push_back(item.second);
    }
    const auto sps_nalus = DepacketizeRfc6184(sps_pkts);
    EXPECT_TRUE(sps_nalus.size() >= 3u);
    if (sps_nalus.size() >= 3u) {
        EXPECT_TRUE(sps_nalus[0].data == kSps2);
        EXPECT_TRUE(sps_nalus[1].data == kPps2);
        EXPECT_TRUE(sps_nalus[2].data == kIdr3);
    }

    ::close(sps_tcp_fd);
    ::close(cap_tcp_fd);
    ::close(udp_ctrl_fd);
    ::close(udp_media_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

// Regression test for Blocker #1:
//  (a) Malformed request (400) while Playing unsubscribes immediately & enters Draining cleanly;
//  (b) Half-close (shutdown SHUT_WR) / stalled read after TEARDOWN drains without EPOLLRDHUP spin
//      and closes on flush timeout (no zombie fd);
//  (c) PendingDescribe recv_buf_ flood immediately returns 413, unsubscribes cold-start stream,
//      reclaims PortPool 100%, and does not spin.
void TestBlocker1DrainingHalfCloseErrorTeardownAndPendingFlood() {
    gb28181::EventLoop loop;
    gb28181::PortPool pool(15330, 15350);
    const size_t initial_ports = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 80;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    rcfg.idle_setup_timeout_ms = 120;
    rcfg.max_request_header_bytes = 1024;
    rcfg.max_request_body_bytes = 1024;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    const std::vector<uint8_t> kSps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> kPps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> kIdr = {0x65, 0x88, 0x84, 0x21, 0xA0};

    // Subcase C: PendingDescribe recv_buf_ flood -> immediate 413 + stream cancelled + port reclaimed
    {
        int flood_fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(flood_fd >= 0);
        std::string payload = "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n";
        payload.append(3000u, 'X');
        SendAllTcp(flood_fd, payload);

        std::string resp;
        bool eof = false;
        auto tid = loop.RunEvery(5, [&]() {
            DrainTcp(flood_fd, resp, eof);
            if (eof && sm.ActiveStreamCount() == 0 && pool.FreeCount() == initial_ports &&
                rtsp.active_connection_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_TRUE(resp.find("RTSP/1.0 413 ") == 0);
        EXPECT_TRUE(eof);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_ports);
        EXPECT_EQ(rtsp.active_connection_count(), 0u);
        ::close(flood_fd);
        std::string drain;
        while (RecvUdpStr(cam_fd, drain)) {}
    }

    // Subcase A: Malformed request (400) while Playing immediately unsubscribes & tears down cleanly
    {
        int fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(fd >= 0);
        SendAllTcp(fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

        bool sent_200 = false, got_ack = false, pushed_init = false, got_bye = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;
        std::string raw;
        bool eof = false;
        ParsedRtspStream parsed;
        int step = 0;

        auto tid = loop.RunEvery(5, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "b1a"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    got_bye = true;
                    SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                }
            }
            if (got_ack && !pushed_init) {
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000, 1000,
                                   MakeAnnexB({kSps, kPps, kIdr}), true);
                SendPsFrameOverRtp(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040, 1040,
                                   MakeAnnexB({{0x41, 0x9A, 0x01}}), false);
                pushed_init = true;
            }
            DrainTcp(fd, raw, eof);
            ConsumeRtspClientStream(raw, parsed);

            if (step == 0 && parsed.responses.size() >= 1) {
                SendAllTcp(fd, "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                step = 1;
            } else if (step == 1 && parsed.responses.size() >= 2) {
                const std::string sid = ExtractSessionId(parsed.responses[1]);
                SendAllTcp(fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + sid + "\r\n\r\n");
                step = 2;
            } else if (step == 2 && parsed.responses.size() >= 3) {
                // Send malformed request (missing CSeq) while Playing + half-close write end!
                SendAllTcp(fd, "GET_PARAMETER " + base_uri + "/ RTSP/1.0\r\n\r\n");
                ::shutdown(fd, SHUT_WR);
                step = 3;
            } else if (step == 3 && eof && got_bye && sm.ActiveStreamCount() == 0 &&
                       pool.FreeCount() == initial_ports && rtsp.active_connection_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_TRUE(parsed.responses.size() >= 4u);
        if (parsed.responses.size() >= 4u) {
            EXPECT_TRUE(parsed.responses[3].find("RTSP/1.0 400 Bad Request\r\n") == 0);
        }
        EXPECT_TRUE(eof);
        EXPECT_TRUE(got_bye);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_ports);
        EXPECT_EQ(rtsp.active_connection_count(), 0u);
        ::close(fd);
    }

    // Subcase B: Half-closed peer that never reads response during Draining does NOT spin and
    // is reaped cleanly by the Draining flush timer (zero zombie fd).
    {
        int fd = CreateNonBlockingTcpClient(rtsp.local_port(), 4096);
        EXPECT_TRUE(fd >= 0);
        // Pipeline many OPTIONS responses to fill loopback kernel buffer + half-close write end,
        // never calling recv() so server stays in Draining until ArmFlushTimer() reaps it.
        std::string burst;
        for (int i = 1; i <= 1500; ++i) {
            burst += "OPTIONS * RTSP/1.0\r\nCSeq: " + std::to_string(i) + "\r\n\r\n";
        }
        // Send what fits without blocking and immediately half-close write end.
        (void)::send(fd, burst.data(), std::min<size_t>(burst.size(), 16384u), MSG_NOSIGNAL);
        ::shutdown(fd, SHUT_WR);

        int timer_ticks = 0;
        auto hb = loop.RunEvery(15, [&]() {
            ++timer_ticks;
            if (rtsp.active_connection_count() == 0 && timer_ticks >= 3) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(hb);
        loop.CancelTimer(guard);

        EXPECT_EQ(rtsp.active_connection_count(), 0u);
        EXPECT_TRUE(timer_ticks >= 3);
        ::close(fd);
    }

    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

// Ticket 13 Cycle 2: Full H.265 RTSP flow — cold-start PendingDescribe -> H265/90000 SDP ->
// TCP Interleaved FU(Type=49) reassembly + concurrent UDP next-IRAP + slow-client isolation + TEARDOWN reclaim.
void TestRtspH265TcpFuUdpNextIrapSlowClientAndTeardown() {
    auto send_h265_ps = [](int udp_fd,
                           uint16_t dst_port,
                           uint32_t ssrc,
                           uint16_t& seq,
                           int64_t pts_ms,
                           const std::vector<uint8_t>& annexb,
                           bool include_psm) {
        std::vector<uint8_t> ps;
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader());
        if (include_psm) {
            gb28181_test::AppendBytes(ps, gb28181_test::SpecC1SystemHeader());
            const std::vector<uint8_t> psm_h265 = {
                0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
                0x00, 0x00, 0x00, 0x04,
                0x24, 0xE0, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00
            };
            gb28181_test::AppendBytes(ps, psm_h265);
        }
        gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts_ms * 90, pts_ms * 90, annexb));
        const uint32_t ts_90k = static_cast<uint32_t>(pts_ms * 90);
        for (size_t off = 0; off < ps.size(); off += 1200) {
            const size_t n = std::min<size_t>(1200, ps.size() - off);
            std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                       ps.begin() + static_cast<std::ptrdiff_t>(off + n));
            auto rtp = BuildRtpPacket(seq++, ts_90k, ssrc, chunk, off + n == ps.size());
            (void)SendUdp(udp_fd, dst_port, rtp.data(), rtp.size());
        }
    };

    auto depacketize_rfc7798 = [](const std::vector<std::vector<uint8_t>>& rtp_pkts) {
        std::vector<std::vector<uint8_t>> nalus;
        std::vector<uint8_t> fu_buf;
        bool in_fu = false;
        for (const auto& pkt : rtp_pkts) {
            gb28181::RtpPacketView v;
            if (!gb28181::ParseRtpPacket(pkt.data(), pkt.size(), v) || v.payload_len < 2) continue;
            const uint8_t ntype = static_cast<uint8_t>((v.payload[0] >> 1) & 0x3Fu);
            if (ntype == 49u && v.payload_len >= 3) {
                const uint8_t fu0 = v.payload[0];
                const uint8_t fu1 = v.payload[1];
                const uint8_t fu2 = v.payload[2];
                const bool s = (fu2 & 0x80u) != 0;
                const bool e = (fu2 & 0x40u) != 0;
                if (s) {
                    fu_buf.clear();
                    fu_buf.push_back(static_cast<uint8_t>((fu0 & 0x81u) | ((fu2 & 0x3Fu) << 1)));
                    fu_buf.push_back(fu1);
                    fu_buf.insert(fu_buf.end(), v.payload + 3, v.payload + v.payload_len);
                    in_fu = true;
                } else if (in_fu) {
                    fu_buf.insert(fu_buf.end(), v.payload + 3, v.payload + v.payload_len);
                }
                if (e && in_fu) {
                    nalus.push_back(std::move(fu_buf));
                    fu_buf.clear();
                    in_fu = false;
                }
            } else {
                nalus.emplace_back(v.payload, v.payload + v.payload_len);
            }
        }
        return nalus;
    };

    gb28181::EventLoop loop;
    gb28181::PortPool pool(15400, 15420);
    const size_t initial_free = pool.FreeCount();
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.public_ip = "127.0.0.1";
    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = 2000;
    sm_cfg.idle_timeout_ms = 120;
    gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

    uint16_t cam_port = 0;
    int cam_fd = CreateUdpSocket(cam_port);
    EXPECT_TRUE(cam_fd >= 0);
    RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

    gb28181::RtspServerConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.public_ip = "127.0.0.1";
    rcfg.slow_client_max_bytes = 32u * 1024u;
    rcfg.max_write_bytes_per_tick = 65536u;
    gb28181::RtspServer rtsp(loop, sm, rcfg);
    EXPECT_TRUE(rtsp.Start());

    const std::string base_uri =
        "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
    const std::vector<uint8_t> kVps = {0x40, 0x01, 0x0C, 0x80};
    const std::vector<uint8_t> kSps = {0x42, 0x01, 0x60, 0x80};
    const std::vector<uint8_t> kPps = {0x44, 0x01, 0xC1, 0x40};
    std::vector<uint8_t> kBigIdr(3000u);
    kBigIdr[0] = 0x26; // IDR_W_RADL (19)
    kBigIdr[1] = 0x01;
    kBigIdr[2] = 0x80; // first_slice_segment_in_pic_flag = 1
    for (size_t i = 3; i < kBigIdr.size(); ++i) {
        kBigIdr[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
    }
    const std::vector<uint8_t> kPreTrail = {0x00, 0x01, 0x80, 0xDE, 0xAD};
    const std::vector<uint8_t> kLiveCra  = {0x2A, 0x01, 0x80, 0xCA, 0xFE, 0x01};
    const std::vector<uint8_t> kAfterSlow = {0x02, 0x01, 0x80, 0xBE, 0xEF};

    uint16_t udp_port = 0;
    int udp_media_fd = CreateUdpSocket(udp_port);
    int tcp_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    int udp_ctrl_fd = CreateNonBlockingTcpClient(rtsp.local_port());
    int slow_fd = CreateNonBlockingTcpClient(rtsp.local_port(), 4096);
    EXPECT_TRUE(udp_media_fd >= 0 && tcp_fd >= 0 && udp_ctrl_fd >= 0 && slow_fd >= 0);

    // Cold-start DESCRIBE from all 3 clients -> single INVITE
    SendAllTcp(tcp_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
    SendAllTcp(udp_ctrl_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
    SendAllTcp(slow_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

    int invite_count = 0, bye_count = 0;
    bool sent_200 = false, got_ack = false, pushed_init = false;
    uint16_t gw_rtp_port = 0, rtp_seq = 1;
    uint32_t gw_ssrc = 0;

    std::string tcp_raw, udp_raw, slow_raw, mid_raw;
    bool tcp_eof = false, udp_eof = false, slow_eof = false, mid_eof = false;
    ParsedRtspStream tcp_parsed, udp_parsed, slow_parsed, mid_parsed;
    std::vector<std::vector<uint8_t>> udp_pkts;
    std::string tcp_sid, udp_sid, slow_sid, mid_sid;
    int mid_fd = -1;
    int mid_step = 0; // 0: not started, 1: DESCRIBE sent, 2: SETUP sent, 3: PLAY sent, 4: TEARDOWN sent
    int stage = 0;
    uint64_t stage_ts = 0;
    int burst_sent = 0;
    int64_t pts_ms = 1200;

    auto tid = loop.RunEvery(5, [&]() {
        std::string pkt;
        while (RecvUdpStr(cam_fd, pkt)) {
            gb28181::SipMessage msg;
            if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
            if (msg.method == "INVITE") {
                ++invite_count;
                gb28181::GbSdpInfo sdp;
                if (!sent_200 && gb28181::ParseGbSdp(msg.body, sdp)) {
                    gw_rtp_port = sdp.port;
                    gw_ssrc = sdp.ssrc;
                    const std::string ans = gb28181::BuildGbInviteSdp(
                        "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                    SendUdpStr(cam_fd, sip.local_port(),
                               gb28181::BuildSipResponse(
                                   msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "h5"));
                    sent_200 = true;
                }
            } else if (msg.method == "ACK") {
                got_ack = true;
            } else if (msg.method == "BYE") {
                ++bye_count;
                SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
            }
        }

        if (got_ack && !pushed_init) {
            send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1000,
                         MakeAnnexB({kVps, kSps, kPps, kBigIdr}), true);
            send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1040,
                         MakeAnnexB({{0x02, 0x01, 0x80, 0x11}}), false);
            pushed_init = true;
        }

        uint8_t ubuf[2048];
        for (;;) {
            ssize_t n = ::recvfrom(udp_media_fd, ubuf, sizeof(ubuf), 0, nullptr, nullptr);
            if (n <= 0) break;
            udp_pkts.emplace_back(ubuf, ubuf + n);
        }
        DrainTcp(tcp_fd, tcp_raw, tcp_eof);
        ConsumeRtspClientStream(tcp_raw, tcp_parsed);
        DrainTcp(udp_ctrl_fd, udp_raw, udp_eof);
        ConsumeRtspClientStream(udp_raw, udp_parsed);
        if (stage < 2) {
            DrainTcp(slow_fd, slow_raw, slow_eof);
            ConsumeRtspClientStream(slow_raw, slow_parsed);
        }
        if (mid_fd >= 0) {
            DrainTcp(mid_fd, mid_raw, mid_eof);
            ConsumeRtspClientStream(mid_raw, mid_parsed);
        }

        if (stage == 0 && tcp_parsed.responses.size() >= 1 &&
            udp_parsed.responses.size() >= 1 && slow_parsed.responses.size() >= 1) {
            SendAllTcp(tcp_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                       "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            SendAllTcp(udp_ctrl_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                       "Transport: RTP/AVP/UDP;unicast;client_port=" +
                           std::to_string(udp_port) + "-" + std::to_string(udp_port + 1) + "\r\n\r\n");
            SendAllTcp(slow_fd,
                       "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                       "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
            stage = 1;
        } else if (stage == 1 && tcp_parsed.responses.size() >= 2 &&
                   udp_parsed.responses.size() >= 2 && slow_parsed.responses.size() >= 2) {
            tcp_sid = ExtractSessionId(tcp_parsed.responses[1]);
            udp_sid = ExtractSessionId(udp_parsed.responses[1]);
            slow_sid = ExtractSessionId(slow_parsed.responses[1]);
            SendAllTcp(tcp_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + tcp_sid + "\r\n\r\n");
            SendAllTcp(udp_ctrl_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + udp_sid + "\r\n\r\n");
            SendAllTcp(slow_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + slow_sid + "\r\n\r\n");
            stage = 2;
        } else if (stage == 2 && tcp_parsed.responses.size() >= 3 && udp_parsed.responses.size() >= 3) {
            send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1080, MakeAnnexB({kPreTrail}), false);
            send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1120, MakeAnnexB({kLiveCra}), false);
            send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, 1160, MakeAnnexB({{0x02, 0x01, 0x80, 0x22}}), false);
            stage = 25;
            stage_ts = gb28181::EventLoop::NowMs();
        } else if (stage == 25) {
            // Mid-stream join on already-Streaming H.265 stream: zero new frames sent during
            // DESCRIBE/SETUP/PLAY -> must fast-start immediately from GOP cache (VPS/SPS/PPS + kLiveCra).
            if (mid_step == 0 && !udp_pkts.empty()) {
                mid_fd = CreateNonBlockingTcpClient(rtsp.local_port());
                if (mid_fd >= 0) {
                    SendAllTcp(mid_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
                    mid_step = 1;
                }
            } else if (mid_step == 1 && mid_parsed.responses.size() >= 1) {
                SendAllTcp(mid_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                mid_step = 2;
            } else if (mid_step == 2 && mid_parsed.responses.size() >= 2) {
                mid_sid = ExtractSessionId(mid_parsed.responses[1]);
                SendAllTcp(mid_fd,
                           "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + mid_sid + "\r\n\r\n");
                mid_step = 3;
            } else if (mid_step == 3 && mid_parsed.responses.size() >= 3 &&
                       mid_parsed.interleaved.size() >= 4) {
                SendAllTcp(mid_fd,
                           "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + mid_sid + "\r\n\r\n");
                mid_step = 4;
            } else if (mid_step == 4 && mid_parsed.responses.size() >= 4) {
                ::close(mid_fd);
                mid_fd = -1;
                stage = 3;
                stage_ts = gb28181::EventLoop::NowMs();
            }
        } else if (stage == 3) {
            if (rtsp.slow_client_disconnects() < 1 && burst_sent < 120) {
                std::vector<uint8_t> big_p(16000u, 0x5Au);
                big_p[0] = 0x02;
                big_p[1] = 0x01;
                big_p[2] = 0x80;
                send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, pts_ms, MakeAnnexB({big_p}), false);
                pts_ms += 40;
                ++burst_sent;
            } else if (rtsp.slow_client_disconnects() >= 1 ||
                       gb28181::EventLoop::NowMs() - stage_ts > 1500) {
                send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, pts_ms, MakeAnnexB({kAfterSlow}), false);
                send_h265_ps(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, pts_ms + 40,
                             MakeAnnexB({{0x02, 0x01, 0x80, 0x99}}), false);
                stage = 4;
                stage_ts = gb28181::EventLoop::NowMs();
            }
        } else if (stage == 4 && gb28181::EventLoop::NowMs() - stage_ts >= 60) {
            SendAllTcp(tcp_fd, "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + tcp_sid + "\r\n\r\n");
            SendAllTcp(udp_ctrl_fd, "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + udp_sid + "\r\n\r\n");
            stage = 5;
        } else if (stage == 5 && bye_count >= 1 && sm.ActiveStreamCount() == 0 &&
                   rtsp.active_connection_count() == 0) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(3500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tid);
    loop.CancelTimer(guard);

    EXPECT_EQ(invite_count, 1);
    EXPECT_EQ(bye_count, 1);
    EXPECT_EQ(sm.ActiveStreamCount(), 0u);
    EXPECT_EQ(pool.FreeCount(), initial_free);
    EXPECT_TRUE(rtsp.slow_client_disconnects() >= 1u);

    EXPECT_EQ(tcp_parsed.responses.size(), 4u);
    if (tcp_parsed.responses.size() >= 4u) {
        const std::string& desc = tcp_parsed.responses[0];
        EXPECT_TRUE(desc.find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(desc.find("a=rtpmap:96 H265/90000\r\n") != std::string::npos);
        EXPECT_TRUE(desc.find("sprop-vps=QAEMgA==; sprop-sps=QgFggA==; sprop-pps=RAHBQA==") !=
                    std::string::npos);
        EXPECT_TRUE(tcp_parsed.responses[1].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(tcp_parsed.responses[2].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(tcp_parsed.responses[2].find("RTP-Info:") != std::string::npos);
        EXPECT_TRUE(tcp_parsed.responses[3].find("RTSP/1.0 200 OK\r\n") == 0);
    }

    // Mid-stream H.265 joiner must receive 200 OK on all 4 methods and cached IRAP + inline VPS/SPS/PPS
    // without any new upstream keyframe.
    EXPECT_EQ(mid_parsed.responses.size(), 4u);
    if (mid_parsed.responses.size() >= 4u) {
        EXPECT_TRUE(mid_parsed.responses[0].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(mid_parsed.responses[0].find("a=rtpmap:96 H265/90000\r\n") != std::string::npos);
        EXPECT_TRUE(mid_parsed.responses[1].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(mid_parsed.responses[2].find("RTSP/1.0 200 OK\r\n") == 0);
        EXPECT_TRUE(mid_parsed.responses[2].find("RTP-Info:") != std::string::npos);
        EXPECT_TRUE(mid_parsed.responses[3].find("RTSP/1.0 200 OK\r\n") == 0);
    }
    {
        std::vector<std::vector<uint8_t>> mid_rtp;
        for (const auto& item : mid_parsed.interleaved) {
            if (item.first == 0) mid_rtp.push_back(item.second);
        }
        const auto mid_nalus = depacketize_rfc7798(mid_rtp);
        bool mid_vps = false, mid_sps = false, mid_pps = false, mid_cra = false;
        for (const auto& n : mid_nalus) {
            if (n == kVps) mid_vps = true;
            if (n == kSps) mid_sps = true;
            if (n == kPps) mid_pps = true;
            if (n == kLiveCra) mid_cra = true;
        }
        EXPECT_TRUE(mid_vps && mid_sps && mid_pps && mid_cra);
    }

    std::vector<std::vector<uint8_t>> tcp_rtp;
    for (const auto& item : tcp_parsed.interleaved) {
        if (item.first == 0) tcp_rtp.push_back(item.second);
    }
    const auto tcp_nalus = depacketize_rfc7798(tcp_rtp);
    bool tcp_vps = false, tcp_sps = false, tcp_pps = false, tcp_idr = false, tcp_after_slow = false;
    for (const auto& n : tcp_nalus) {
        if (n == kVps) tcp_vps = true;
        if (n == kSps) tcp_sps = true;
        if (n == kPps) tcp_pps = true;
        if (n == kBigIdr) tcp_idr = true;
        if (n == kAfterSlow) tcp_after_slow = true;
    }
    EXPECT_TRUE(tcp_vps && tcp_sps && tcp_pps && tcp_idr && tcp_after_slow);

    const auto udp_nalus = depacketize_rfc7798(udp_pkts);
    bool udp_saw_old_idr = false, udp_saw_pre_trail = false, udp_saw_cra = false, udp_saw_after_slow = false;
    for (const auto& n : udp_nalus) {
        if (n == kBigIdr) udp_saw_old_idr = true;
        if (n == kPreTrail) udp_saw_pre_trail = true;
        if (n == kLiveCra) udp_saw_cra = true;
        if (n == kAfterSlow) udp_saw_after_slow = true;
    }
    EXPECT_TRUE(!udp_saw_old_idr);
    EXPECT_TRUE(!udp_saw_pre_trail);
    EXPECT_TRUE(udp_saw_cra);
    EXPECT_TRUE(udp_saw_after_slow);

    if (mid_fd >= 0) ::close(mid_fd);
    ::close(tcp_fd);
    ::close(udp_ctrl_fd);
    ::close(slow_fd);
    ::close(udp_media_fd);
    ::close(cam_fd);
    rtsp.Stop();
    sip.Stop();
}

// 15. Ticket 14 Cycle 3: RTSP dual-track (trackID=0 H.265 + trackID=1 G.711A) over TCP Interleaved
//     + UDP dual sockets + concurrent video-only client + periodic 28B RTCP SR + 404/461 errors + teardown.
void TestRtspDualTrackAudioAndPeriodicRtcpSr() {
    const std::vector<uint8_t> psm_h265_pcma = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x24, 0xE0, 0x00, 0x00,
        0x90, 0xC0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const std::vector<uint8_t> psm_h264_only = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x04,
        0x1B, 0xE0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    auto send_ps_pack = [](int cam_fd, uint16_t dst_port, uint32_t ssrc, uint16_t& seq,
                           const std::vector<uint8_t>& ps, uint32_t rtp_ts) {
        constexpr size_t kMaxChunk = 1200;
        for (size_t off = 0; off < ps.size(); off += kMaxChunk) {
            const size_t n = std::min(kMaxChunk, ps.size() - off);
            std::vector<uint8_t> chunk(ps.begin() + static_cast<std::ptrdiff_t>(off),
                                       ps.begin() + static_cast<std::ptrdiff_t>(off + n));
            const bool is_last = (off + n == ps.size());
            auto rtp = BuildRtpPacket(seq++, rtp_ts, ssrc, chunk, is_last);
            SendUdp(cam_fd, dst_port, rtp.data(), rtp.size());
        }
    };

    // Part A: Dual-track TCP Interleaved + Dual-track UDP + Concurrent Video-only client + Periodic SR + 461 collision
    {
        gb28181::EventLoop loop;
        gb28181::PortPool pool(15500, 15520);
        const size_t initial_free = pool.FreeCount();
        gb28181::SipServerConfig sip_cfg;
        sip_cfg.bind_ip = "127.0.0.1";
        sip_cfg.bind_port = 0;
        sip_cfg.public_ip = "127.0.0.1";
        gb28181::SipServer sip(loop, sip_cfg);
        EXPECT_TRUE(sip.Start());

        gb28181::StreamManagerConfig sm_cfg;
        sm_cfg.invite_timeout_ms = 2000;
        sm_cfg.idle_timeout_ms = 100;
        gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

        gb28181::RtspServerConfig rcfg;
        rcfg.bind_ip = "127.0.0.1";
        rcfg.bind_port = 0;
        rcfg.public_ip = "127.0.0.1";
        rcfg.rtcp_sr_interval_ms = 60; // Fast periodic SR for deterministic test
        gb28181::RtspServer rtsp(loop, sm, rcfg);
        EXPECT_TRUE(rtsp.Start());

        const std::string base_uri =
            "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
        const std::vector<uint8_t> kVps = {0x40, 0x01, 0x0C, 0x80};
        const std::vector<uint8_t> kSps = {0x42, 0x01, 0x60, 0x80};
        const std::vector<uint8_t> kPps = {0x44, 0x01, 0xC1, 0x40};
        const std::vector<uint8_t> kIdr = {0x26, 0x01, 0x80, 0xAA, 0xBB};
        const std::vector<uint8_t> kTrail = {0x02, 0x01, 0x80, 0x11, 0x22};

        uint16_t uv_rtp_port = 0, uv_rtcp_port = 0, ua_rtp_port = 0, ua_rtcp_port = 0;
        int uv_rtp_fd = CreateUdpSocket(uv_rtp_port);
        int uv_rtcp_fd = CreateUdpSocket(uv_rtcp_port);
        int ua_rtp_fd = CreateUdpSocket(ua_rtp_port);
        int ua_rtcp_fd = CreateUdpSocket(ua_rtcp_port);
        if (uv_rtcp_port < uv_rtp_port) {
            std::swap(uv_rtp_fd, uv_rtcp_fd);
            std::swap(uv_rtp_port, uv_rtcp_port);
        }
        if (ua_rtcp_port < ua_rtp_port) {
            std::swap(ua_rtp_fd, ua_rtcp_fd);
            std::swap(ua_rtp_port, ua_rtcp_port);
        }
        int tcp_fd = CreateNonBlockingTcpClient(rtsp.local_port());
        int udp_ctrl_fd = CreateNonBlockingTcpClient(rtsp.local_port());
        int vonly_fd = CreateNonBlockingTcpClient(rtsp.local_port());
        EXPECT_TRUE(uv_rtp_fd >= 0 && uv_rtcp_fd >= 0 && ua_rtp_fd >= 0 && ua_rtcp_fd >= 0);
        EXPECT_TRUE(tcp_fd >= 0 && udp_ctrl_fd >= 0 && vonly_fd >= 0);

        SendAllTcp(tcp_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
        SendAllTcp(udp_ctrl_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
        SendAllTcp(vonly_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

        int invite_count = 0, bye_count = 0;
        bool sent_200 = false, got_ack = false, pushed_init = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;

        std::string tcp_raw, udp_raw, vonly_raw;
        bool tcp_eof = false, udp_eof = false, vonly_eof = false;
        ParsedRtspStream tcp_parsed, udp_parsed, vonly_parsed;
        std::vector<std::vector<uint8_t>> uv_rtp_pkts, uv_rtcp_pkts, ua_rtp_pkts, ua_rtcp_pkts;
        std::string tcp_sid, udp_sid, vonly_sid;
        int stage = 0;
        uint64_t play_ms = 0;
        int live_ticks = 0;

        auto drain_udp = [](int fd, std::vector<std::vector<uint8_t>>& out) {
            uint8_t buf[2048];
            for (;;) {
                ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, nullptr, nullptr);
                if (n <= 0) break;
                out.emplace_back(buf, buf + n);
            }
        };

        auto tid = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE") {
                    ++invite_count;
                    gb28181::GbSdpInfo sdp;
                    if (!sent_200 && gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "dt"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    ++bye_count;
                    SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                }
            }

            if (got_ack && !pushed_init) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h265_pcma);
                gb28181_test::AppendBytes(
                    ps, gb28181_test::BuildPes(0xE0, 90000, 90000, MakeAnnexB({kVps, kSps, kPps, kIdr})));
                gb28181_test::AppendBytes(
                    ps, gb28181_test::BuildPes(0xE0, 93600, 93600, MakeAnnexB({kTrail})));
                send_ps_pack(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 90000);
                pushed_init = true;
            }

            drain_udp(uv_rtp_fd, uv_rtp_pkts);
            drain_udp(uv_rtcp_fd, uv_rtcp_pkts);
            drain_udp(ua_rtp_fd, ua_rtp_pkts);
            drain_udp(ua_rtcp_fd, ua_rtcp_pkts);
            DrainTcp(tcp_fd, tcp_raw, tcp_eof);
            ConsumeRtspClientStream(tcp_raw, tcp_parsed);
            DrainTcp(udp_ctrl_fd, udp_raw, udp_eof);
            ConsumeRtspClientStream(udp_raw, udp_parsed);
            DrainTcp(vonly_fd, vonly_raw, vonly_eof);
            ConsumeRtspClientStream(vonly_raw, vonly_parsed);

            if (stage == 0 && tcp_parsed.responses.size() >= 1 &&
                udp_parsed.responses.size() >= 1 && vonly_parsed.responses.size() >= 1) {
                SendAllTcp(tcp_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                SendAllTcp(udp_ctrl_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                           "Transport: RTP/AVP/UDP;unicast;client_port=" +
                               std::to_string(uv_rtp_port) + "-" + std::to_string(uv_rtcp_port) + "\r\n\r\n");
                SendAllTcp(vonly_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                stage = 1;
            } else if (stage == 1 && tcp_parsed.responses.size() >= 2 &&
                       udp_parsed.responses.size() >= 2 && vonly_parsed.responses.size() >= 2) {
                tcp_sid = ExtractSessionId(tcp_parsed.responses[1]);
                udp_sid = ExtractSessionId(udp_parsed.responses[1]);
                vonly_sid = ExtractSessionId(vonly_parsed.responses[1]);
                // First test TCP interleaved channel collision (0-1 overlaps trackID=0) -> expect 461
                SendAllTcp(tcp_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 3\r\n"
                           "Session: " + tcp_sid + "\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                SendAllTcp(udp_ctrl_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 3\r\n"
                           "Session: " + udp_sid + "\r\n"
                           "Transport: RTP/AVP/UDP;unicast;client_port=" +
                               std::to_string(ua_rtp_port) + "-" + std::to_string(ua_rtcp_port) + "\r\n\r\n");
                // Video-only client goes straight to PLAY without setting up trackID=1
                SendAllTcp(vonly_fd,
                           "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 3\r\nSession: " + vonly_sid + "\r\n\r\n");
                stage = 2;
            } else if (stage == 2 && tcp_parsed.responses.size() >= 3 &&
                       udp_parsed.responses.size() >= 3 && vonly_parsed.responses.size() >= 3) {
                // Now setup trackID=1 on non-overlapping interleaved=2-3
                SendAllTcp(tcp_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 4\r\n"
                           "Session: " + tcp_sid + "\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
                stage = 3;
            } else if (stage == 3 && tcp_parsed.responses.size() >= 4) {
                SendAllTcp(tcp_fd,
                           "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 5\r\nSession: " + tcp_sid + "\r\n\r\n");
                SendAllTcp(udp_ctrl_fd,
                           "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + udp_sid + "\r\n\r\n");
                stage = 4;
                play_ms = gb28181::EventLoop::NowMs();
            } else if (stage == 4 && tcp_parsed.responses.size() >= 5 && udp_parsed.responses.size() >= 4) {
                if (live_ticks < 4) {
                    const int64_t vpts = 97200 + static_cast<int64_t>(live_ticks) * 3600;
                    std::vector<uint8_t> ps;
                    if (live_ticks == 0) {
                        // Send a live IRAP so UDP client exits waiting_for_idr_
                        gb28181_test::AppendBytes(
                            ps, gb28181_test::BuildPes(0xE0, vpts, vpts, MakeAnnexB({kIdr})));
                        // Simulate B-frame reordering: P-frame PTS jumps +18000 (+200ms) ahead of DTS.
                        gb28181_test::AppendBytes(
                            ps, gb28181_test::BuildPes(0xE0, vpts + 18000, vpts + 3600, MakeAnnexB({kTrail})));
                    } else {
                        gb28181_test::AppendBytes(
                            ps, gb28181_test::BuildPes(0xE0, vpts + 3600, vpts + 3600, MakeAnnexB({kTrail})));
                    }
                    // 2 x 160B PCMA frames per tick
                    const int64_t apts = 97200 + static_cast<int64_t>(live_ticks) * 3600;
                    gb28181_test::AppendBytes(
                        ps, gb28181_test::BuildPes(0xC0, apts, std::nullopt, std::vector<uint8_t>(320, 0xD5)));
                    send_ps_pack(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, static_cast<uint32_t>(vpts));
                    ++live_ticks;
                }
                if (gb28181::EventLoop::NowMs() - play_ms >= 180) {
                    SendAllTcp(tcp_fd,
                               "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 6\r\nSession: " + tcp_sid + "\r\n\r\n");
                    SendAllTcp(udp_ctrl_fd,
                               "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 5\r\nSession: " + udp_sid + "\r\n\r\n");
                    SendAllTcp(vonly_fd,
                               "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + vonly_sid + "\r\n\r\n");
                    stage = 5;
                }
            } else if (stage == 5 && bye_count >= 1 && sm.ActiveStreamCount() == 0 &&
                       rtsp.active_connection_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(2500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_EQ(invite_count, 1);
        EXPECT_EQ(bye_count, 1);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_free);
        EXPECT_EQ(rtsp.active_connection_count(), 0u);

        // Verify TCP dual-track responses (including 461 on channel overlap & dual-track RTP-Info)
        EXPECT_EQ(tcp_parsed.responses.size(), 6u);
        if (tcp_parsed.responses.size() >= 6u) {
            EXPECT_TRUE(tcp_parsed.responses[0].find("a=rtpmap:96 H265/90000\r\n") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[0].find("m=audio 0 RTP/AVP 8\r\n") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[0].find("a=control:trackID=1\r\n") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[1].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(tcp_parsed.responses[2].find("RTSP/1.0 461 ") == 0); // Channel collision
            EXPECT_TRUE(tcp_parsed.responses[3].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(tcp_parsed.responses[3].find("interleaved=2-3") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[4].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(tcp_parsed.responses[4].find("trackID=0;seq=") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[4].find("trackID=1;seq=") != std::string::npos);
            EXPECT_TRUE(tcp_parsed.responses[5].find("RTSP/1.0 200 OK\r\n") == 0);
        }

        // Verify TCP interleaved channels: $0 video PT=96, $1 video SR (>=2), $2 audio PT=8 160B, $3 audio SR (>=2),
        // AND initial $1/$3 RTCP SRs precede the first $0/$2 RTP packets, AND periodic SRs remain linear
        // (immune to +200ms B/P-frame PTS reordering).
        size_t tcp_v_rtp = 0, tcp_v_sr = 0, tcp_a_rtp = 0, tcp_a_sr = 0;
        size_t first_v_rtp_idx = SIZE_MAX, first_v_sr_idx = SIZE_MAX;
        size_t first_a_rtp_idx = SIZE_MAX, first_a_sr_idx = SIZE_MAX;
        std::vector<std::vector<uint8_t>> tcp_v_srs;
        uint32_t prev_a_ts = 0;
        bool has_prev_a_ts = false;
        bool saw_a_step_160 = false;
        for (size_t idx = 0; idx < tcp_parsed.interleaved.size(); ++idx) {
            const auto& item = tcp_parsed.interleaved[idx];
            if (item.first == 0) {
                gb28181::RtpPacketView v;
                if (gb28181::ParseRtpPacket(item.second.data(), item.second.size(), v) &&
                    v.payload_type == 96u) {
                    if (first_v_rtp_idx == SIZE_MAX) first_v_rtp_idx = idx;
                    ++tcp_v_rtp;
                }
            } else if (item.first == 1) {
                if (item.second.size() == 28u && item.second[0] == 0x80u && item.second[1] == 0xC8u) {
                    if (first_v_sr_idx == SIZE_MAX) first_v_sr_idx = idx;
                    tcp_v_srs.push_back(item.second);
                    ++tcp_v_sr;
                }
            } else if (item.first == 2) {
                gb28181::RtpPacketView a;
                if (gb28181::ParseRtpPacket(item.second.data(), item.second.size(), a) &&
                    a.payload_type == 8u && a.payload_len == 160u) {
                    if (first_a_rtp_idx == SIZE_MAX) first_a_rtp_idx = idx;
                    ++tcp_a_rtp;
                    if (has_prev_a_ts && a.timestamp - prev_a_ts == 160u) {
                        saw_a_step_160 = true;
                    }
                    prev_a_ts = a.timestamp;
                    has_prev_a_ts = true;
                }
            } else if (item.first == 3) {
                if (item.second.size() == 28u && item.second[0] == 0x80u && item.second[1] == 0xC8u) {
                    if (first_a_sr_idx == SIZE_MAX) first_a_sr_idx = idx;
                    ++tcp_a_sr;
                }
            }
        }
        EXPECT_TRUE(tcp_v_rtp >= 4u);
        EXPECT_TRUE(tcp_v_sr >= 2u);
        EXPECT_TRUE(tcp_a_rtp >= 4u);
        EXPECT_TRUE(saw_a_step_160);
        EXPECT_TRUE(tcp_a_sr >= 2u);
        EXPECT_TRUE(first_v_sr_idx < first_v_rtp_idx);
        EXPECT_TRUE(first_a_sr_idx < first_a_rtp_idx);
        if (tcp_v_srs.size() >= 2u) {
            auto read_u32 = [](const std::vector<uint8_t>& b, size_t off) -> uint32_t {
                return (static_cast<uint32_t>(b[off]) << 24) |
                       (static_cast<uint32_t>(b[off + 1]) << 16) |
                       (static_cast<uint32_t>(b[off + 2]) << 8) |
                       static_cast<uint32_t>(b[off + 3]);
            };
            const uint64_t ntp0 = (static_cast<uint64_t>(read_u32(tcp_v_srs[0], 8)) << 32) |
                                  read_u32(tcp_v_srs[0], 12);
            const uint64_t ntp1 = (static_cast<uint64_t>(read_u32(tcp_v_srs[1], 8)) << 32) |
                                  read_u32(tcp_v_srs[1], 12);
            const uint32_t rtp0 = read_u32(tcp_v_srs[0], 16);
            const uint32_t rtp1 = read_u32(tcp_v_srs[1], 16);
            const double d_ntp_s = static_cast<double>(ntp1 - ntp0) / 4294967296.0;
            const double d_rtp_s = static_cast<double>(static_cast<uint32_t>(rtp1 - rtp0)) / 90000.0;
            // Strict linear clock: |d_ntp - d_rtp| < 2ms (not shifted by the +200ms P-frame PTS).
            EXPECT_TRUE(d_ntp_s >= 0.0 && d_rtp_s >= 0.0);
            EXPECT_TRUE((d_ntp_s - d_rtp_s) < 0.002 && (d_rtp_s - d_ntp_s) < 0.002);
        }

        // Verify UDP dual-track responses & packets on all 4 distinct sockets
        EXPECT_EQ(udp_parsed.responses.size(), 5u);
        if (udp_parsed.responses.size() >= 5u) {
            EXPECT_TRUE(udp_parsed.responses[1].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(udp_parsed.responses[2].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(udp_parsed.responses[3].find("RTSP/1.0 200 OK\r\n") == 0);
            EXPECT_TRUE(udp_parsed.responses[3].find("trackID=0;seq=") != std::string::npos);
            EXPECT_TRUE(udp_parsed.responses[3].find("trackID=1;seq=") != std::string::npos);
            EXPECT_TRUE(udp_parsed.responses[4].find("RTSP/1.0 200 OK\r\n") == 0);
        }
        EXPECT_TRUE(uv_rtp_pkts.size() >= 1u);
        EXPECT_TRUE(uv_rtcp_pkts.size() >= 2u);
        EXPECT_TRUE(ua_rtp_pkts.size() >= 4u);
        EXPECT_TRUE(ua_rtcp_pkts.size() >= 2u);
        if (!uv_rtcp_pkts.empty()) {
            EXPECT_EQ(uv_rtcp_pkts[0].size(), 28u);
            EXPECT_EQ(uv_rtcp_pkts[0][0], 0x80u);
            EXPECT_EQ(uv_rtcp_pkts[0][1], 0xC8u);
        }
        if (!ua_rtp_pkts.empty()) {
            gb28181::RtpPacketView ua;
            EXPECT_TRUE(gb28181::ParseRtpPacket(ua_rtp_pkts[0].data(), ua_rtp_pkts[0].size(), ua));
            EXPECT_EQ(ua.payload_type, 8u);
            EXPECT_EQ(ua.payload_len, 160u);
        }
        if (!ua_rtcp_pkts.empty()) {
            EXPECT_EQ(ua_rtcp_pkts[0].size(), 28u);
            EXPECT_EQ(ua_rtcp_pkts[0][0], 0x80u);
            EXPECT_EQ(ua_rtcp_pkts[0][1], 0xC8u);
        }

        // Verify concurrent video-only client received single-track RTP-Info and ZERO audio frames ($2/$3)
        EXPECT_EQ(vonly_parsed.responses.size(), 4u);
        if (vonly_parsed.responses.size() >= 3u) {
            EXPECT_TRUE(vonly_parsed.responses[2].find("trackID=0;seq=") != std::string::npos);
            EXPECT_TRUE(vonly_parsed.responses[2].find("trackID=1") == std::string::npos);
        }
        size_t vonly_v = 0, vonly_other = 0;
        for (const auto& item : vonly_parsed.interleaved) {
            if (item.first == 0) ++vonly_v;
            else if (item.first >= 2) ++vonly_other;
        }
        EXPECT_TRUE(vonly_v >= 4u);
        EXPECT_EQ(vonly_other, 0u);

        ::close(uv_rtp_fd);
        ::close(uv_rtcp_fd);
        ::close(ua_rtp_fd);
        ::close(ua_rtcp_fd);
        ::close(tcp_fd);
        ::close(udp_ctrl_fd);
        ::close(vonly_fd);
        ::close(cam_fd);
        rtsp.Stop();
        sip.Stop();
    }

    // Part B: Pure-video stream (no audio in PSM) -> SETUP trackID=1 returns 404 Not Found
    {
        gb28181::EventLoop loop;
        gb28181::PortPool pool(15530, 15540);
        gb28181::SipServerConfig sip_cfg;
        sip_cfg.bind_ip = "127.0.0.1";
        sip_cfg.bind_port = 0;
        sip_cfg.public_ip = "127.0.0.1";
        gb28181::SipServer sip(loop, sip_cfg);
        EXPECT_TRUE(sip.Start());

        gb28181::StreamManagerConfig sm_cfg;
        sm_cfg.invite_timeout_ms = 1500;
        sm_cfg.idle_timeout_ms = 80;
        gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

        gb28181::RtspServerConfig rcfg;
        rcfg.bind_ip = "127.0.0.1";
        rcfg.bind_port = 0;
        rcfg.public_ip = "127.0.0.1";
        gb28181::RtspServer rtsp(loop, sm, rcfg);
        EXPECT_TRUE(rtsp.Start());

        const std::string base_uri =
            "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
        int fd = CreateNonBlockingTcpClient(rtsp.local_port());
        SendAllTcp(fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

        bool sent_200 = false, got_ack = false, pushed = false, sent_setup1 = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;
        std::string raw;
        bool eof = false;
        ParsedRtspStream parsed;

        auto tid = loop.RunEvery(10, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "vo"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                }
            }
            if (got_ack && !pushed) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h264_only);
                gb28181_test::AppendBytes(
                    ps, gb28181_test::BuildPes(
                            0xE0, 9000, 9000,
                            MakeAnnexB({{0x67, 0x42, 0xC0, 0x1F}, {0x68, 0xCB, 0x80}, {0x65, 0x88, 0x01}})));
                gb28181_test::AppendBytes(
                    ps, gb28181_test::BuildPes(0xE0, 12600, 12600, MakeAnnexB({{0x41, 0x9A, 0x01}})));
                send_ps_pack(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 9000);
                pushed = true;
            }
            DrainTcp(fd, raw, eof);
            ConsumeRtspClientStream(raw, parsed);
            if (!sent_setup1 && parsed.responses.size() >= 1) {
                SendAllTcp(fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 2\r\n"
                           "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
                sent_setup1 = true;
            }
            if (parsed.responses.size() >= 2) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_EQ(parsed.responses.size(), 2u);
        if (parsed.responses.size() >= 2u) {
            EXPECT_TRUE(parsed.responses[0].find("m=audio") == std::string::npos);
            EXPECT_TRUE(parsed.responses[1].find("RTSP/1.0 404 ") == 0);
        }
        ::close(fd);
        ::close(cam_fd);
        rtsp.Stop();
        sip.Stop();
    }

    // Part C: Blocker #3 (mid-stream GOP replay SR anchored to gop.back(), not stale gop[0], and periodic
    //         video+audio SR share identical NTP timestamp) + Dual-track slow-client disconnect & UDP timeout cleanup.
    {
        gb28181::EventLoop loop;
        gb28181::PortPool pool(15550, 15570);
        const size_t initial_free = pool.FreeCount();
        gb28181::SipServerConfig sip_cfg;
        sip_cfg.bind_ip = "127.0.0.1";
        sip_cfg.bind_port = 0;
        sip_cfg.public_ip = "127.0.0.1";
        gb28181::SipServer sip(loop, sip_cfg);
        EXPECT_TRUE(sip.Start());

        gb28181::StreamManagerConfig sm_cfg;
        sm_cfg.invite_timeout_ms = 2000;
        sm_cfg.idle_timeout_ms = 80;
        gb28181::StreamManager sm(loop, sip, pool, sm_cfg);

        uint16_t cam_port = 0;
        int cam_fd = CreateUdpSocket(cam_port);
        EXPECT_TRUE(cam_fd >= 0);
        RegisterDevice(loop, sip, cam_fd, cam_port, kDev1);

        gb28181::RtspServerConfig rcfg;
        rcfg.bind_ip = "127.0.0.1";
        rcfg.bind_port = 0;
        rcfg.public_ip = "127.0.0.1";
        rcfg.slow_client_max_bytes = 32u * 1024u;
        rcfg.max_write_bytes_per_tick = 65536u;
        rcfg.udp_session_timeout_ms = 140;
        rcfg.rtcp_sr_interval_ms = 50;
        gb28181::RtspServer rtsp(loop, sm, rcfg);
        EXPECT_TRUE(rtsp.Start());

        const std::string base_uri =
            "rtsp://127.0.0.1:" + std::to_string(rtsp.local_port()) + "/live/" + kDev1;
        const std::vector<uint8_t> kVps = {0x40, 0x01, 0x0C, 0x80};
        const std::vector<uint8_t> kSps = {0x42, 0x01, 0x60, 0x80};
        const std::vector<uint8_t> kPps = {0x44, 0x01, 0xC1, 0x40};
        const std::vector<uint8_t> kIdr = {0x26, 0x01, 0x80, 0xAA, 0xBB};
        const std::vector<uint8_t> kTrail = {0x02, 0x01, 0x80, 0x11, 0x22};

        // 1. Seed a 2s-spanning GOP (pts 90000 .. 270000) via an initial UDP dual-track client that will time out.
        uint16_t uv_rtp_port = 0, uv_rtcp_port = 0, ua_rtp_port = 0, ua_rtcp_port = 0;
        int uv_rtp_fd = CreateUdpSocket(uv_rtp_port);
        int uv_rtcp_fd = CreateUdpSocket(uv_rtcp_port);
        int ua_rtp_fd = CreateUdpSocket(ua_rtp_port);
        int ua_rtcp_fd = CreateUdpSocket(ua_rtcp_port);
        if (uv_rtcp_port < uv_rtp_port) { std::swap(uv_rtp_fd, uv_rtcp_fd); std::swap(uv_rtp_port, uv_rtcp_port); }
        if (ua_rtcp_port < ua_rtp_port) { std::swap(ua_rtp_fd, ua_rtcp_fd); std::swap(ua_rtp_port, ua_rtcp_port); }
        int udp_fd = CreateNonBlockingTcpClient(rtsp.local_port());
        SendAllTcp(udp_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");

        int mid_fd = -1, slow_fd = -1;
        std::string udp_raw, mid_raw, slow_raw;
        bool udp_eof = false, mid_eof = false, slow_eof = false;
        ParsedRtspStream udp_p, mid_p, slow_p;
        std::string udp_sid, mid_sid, slow_sid;
        bool sent_200 = false, got_ack = false, seeded = false;
        uint16_t gw_rtp_port = 0, rtp_seq = 1;
        uint32_t gw_ssrc = 0;
        int stage = 0;
        int burst = 0;
        int64_t live_pts = 273600;
        bool got_bye = false;

        auto tid = loop.RunEvery(5, [&]() {
            std::string pkt;
            while (RecvUdpStr(cam_fd, pkt)) {
                gb28181::SipMessage msg;
                if (!gb28181::ParseSipMessage(pkt, msg) || !msg.is_request) continue;
                if (msg.method == "INVITE" && !sent_200) {
                    gb28181::GbSdpInfo sdp;
                    if (gb28181::ParseGbSdp(msg.body, sdp)) {
                        gw_rtp_port = sdp.port;
                        gw_ssrc = sdp.ssrc;
                        const std::string ans = gb28181::BuildGbInviteSdp(
                            "34020000002000000001", kDev1, "127.0.0.1", cam_port, gw_ssrc);
                        SendUdpStr(cam_fd, sip.local_port(),
                                   gb28181::BuildSipResponse(
                                       msg, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ans, "pc"));
                        sent_200 = true;
                    }
                } else if (msg.method == "ACK") {
                    got_ack = true;
                } else if (msg.method == "BYE") {
                    got_bye = true;
                    SendUdpStr(cam_fd, sip.local_port(), gb28181::BuildSipResponse(msg, 200, "OK"));
                }
            }

            if (got_ack && !seeded) {
                std::vector<uint8_t> ps;
                gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader(0));
                gb28181_test::AppendBytes(ps, psm_h265_pcma);
                // GOP starts at 90000 and ends at 270000 (2s span); 273600 flushes 270000 into GOP cache.
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 90000, 90000, MakeAnnexB({kVps, kSps, kPps, kIdr})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 270000, 270000, MakeAnnexB({kTrail})));
                gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, 273600, 273600, MakeAnnexB({kTrail})));
                send_ps_pack(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, 90000);
                seeded = true;
            }

            DrainTcp(udp_fd, udp_raw, udp_eof);
            ConsumeRtspClientStream(udp_raw, udp_p);
            if (mid_fd >= 0) {
                DrainTcp(mid_fd, mid_raw, mid_eof);
                ConsumeRtspClientStream(mid_raw, mid_p);
            }
            if (slow_fd >= 0 && stage < 4) {
                DrainTcp(slow_fd, slow_raw, slow_eof);
                ConsumeRtspClientStream(slow_raw, slow_p);
            }

            if (stage == 0 && udp_p.responses.size() >= 1) {
                SendAllTcp(udp_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/UDP;unicast;client_port=" +
                               std::to_string(uv_rtp_port) + "-" + std::to_string(uv_rtcp_port) + "\r\n\r\n");
                mid_fd = CreateNonBlockingTcpClient(rtsp.local_port());
                slow_fd = CreateNonBlockingTcpClient(rtsp.local_port(), 4096);
                SendAllTcp(mid_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
                SendAllTcp(slow_fd, "DESCRIBE " + base_uri + " RTSP/1.0\r\nCSeq: 1\r\n\r\n");
                stage = 1;
            } else if (stage == 1 && udp_p.responses.size() >= 2 &&
                       mid_p.responses.size() >= 1 && slow_p.responses.size() >= 1) {
                udp_sid = ExtractSessionId(udp_p.responses[1]);
                SendAllTcp(udp_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 3\r\nSession: " + udp_sid +
                               "\r\nTransport: RTP/AVP/UDP;unicast;client_port=" +
                               std::to_string(ua_rtp_port) + "-" + std::to_string(ua_rtcp_port) + "\r\n\r\n");
                SendAllTcp(mid_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                SendAllTcp(slow_fd,
                           "SETUP " + base_uri + "/trackID=0 RTSP/1.0\r\nCSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
                stage = 2;
            } else if (stage == 2 && udp_p.responses.size() >= 3 &&
                       mid_p.responses.size() >= 2 && slow_p.responses.size() >= 2) {
                mid_sid = ExtractSessionId(mid_p.responses[1]);
                slow_sid = ExtractSessionId(slow_p.responses[1]);
                SendAllTcp(mid_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 3\r\nSession: " + mid_sid +
                               "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
                SendAllTcp(slow_fd,
                           "SETUP " + base_uri + "/trackID=1 RTSP/1.0\r\nCSeq: 3\r\nSession: " + slow_sid +
                               "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
                SendAllTcp(udp_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + udp_sid + "\r\n\r\n");
                stage = 3;
            } else if (stage == 3 && mid_p.responses.size() >= 3 && slow_p.responses.size() >= 3 &&
                       udp_p.responses.size() >= 4) {
                SendAllTcp(mid_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + mid_sid + "\r\n\r\n");
                SendAllTcp(slow_fd, "PLAY " + base_uri + "/ RTSP/1.0\r\nCSeq: 4\r\nSession: " + slow_sid + "\r\n\r\n");
                stage = 4;
            } else if (stage == 4 && mid_p.responses.size() >= 4) {
                // Burst dual-track large video + audio until slow_fd hits 32KB cap and disconnects
                if (rtsp.slow_client_disconnects() < 1 && burst < 120) {
                    std::vector<uint8_t> big_p(16000u, 0x5Au);
                    big_p[0] = 0x02; big_p[1] = 0x01; big_p[2] = 0x80;
                    std::vector<uint8_t> ps;
                    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, live_pts, live_pts, MakeAnnexB({big_p})));
                    gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xC0, live_pts, std::nullopt, std::vector<uint8_t>(320, 0xD5)));
                    send_ps_pack(cam_fd, gw_rtp_port, gw_ssrc, rtp_seq, ps, static_cast<uint32_t>(live_pts));
                    live_pts += 3600;
                    ++burst;
                } else if (rtsp.slow_client_disconnects() >= 1 && rtsp.udp_timeout_disconnects() >= 1) {
                    // Both slow TCP client and idle dual-track UDP client disconnected cleanly; now TEARDOWN mid_fd
                    SendAllTcp(mid_fd, "TEARDOWN " + base_uri + "/ RTSP/1.0\r\nCSeq: 5\r\nSession: " + mid_sid + "\r\n\r\n");
                    stage = 5;
                }
            } else if (stage == 5 && got_bye && sm.ActiveStreamCount() == 0 &&
                       rtsp.active_connection_count() == 0) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(3000, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(tid);
        loop.CancelTimer(guard);

        EXPECT_TRUE(rtsp.slow_client_disconnects() >= 1u);
        EXPECT_TRUE(rtsp.udp_timeout_disconnects() >= 1u);
        EXPECT_TRUE(!mid_eof || mid_p.responses.size() >= 5u);
        EXPECT_TRUE(got_bye);
        EXPECT_EQ(sm.ActiveStreamCount(), 0u);
        EXPECT_EQ(pool.FreeCount(), initial_free);
        EXPECT_EQ(rtsp.active_connection_count(), 0u);

        // Verify mid_fd's initial $1 video RTCP SR was anchored to gop.back() (270000), NOT stale gop[0] (90000)!
        std::vector<std::vector<uint8_t>> mid_v_srs, mid_a_srs;
        for (const auto& item : mid_p.interleaved) {
            if (item.first == 1 && item.second.size() == 28u && item.second[1] == 0xC8u) {
                mid_v_srs.push_back(item.second);
            } else if (item.first == 3 && item.second.size() == 28u && item.second[1] == 0xC8u) {
                mid_a_srs.push_back(item.second);
            }
        }
        EXPECT_TRUE(mid_v_srs.size() >= 2u);
        EXPECT_TRUE(mid_a_srs.size() >= 2u);
        if (!mid_v_srs.empty()) {
            const uint32_t first_sr_rtp_ts = gb28181::ReadBe32(mid_v_srs[0].data() + 16);
            EXPECT_TRUE(first_sr_rtp_ts >= 270000u);
        }
        // Check that at least one periodic video SR & audio SR share identical 8-byte NTP timestamp.
        bool matched_ntp = false;
        for (const auto& vsr : mid_v_srs) {
            for (const auto& asr : mid_a_srs) {
                if (std::equal(vsr.begin() + 8, vsr.begin() + 16, asr.begin() + 8)) {
                    matched_ntp = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(matched_ntp);

        ::close(uv_rtp_fd);
        ::close(uv_rtcp_fd);
        ::close(ua_rtp_fd);
        ::close(ua_rtcp_fd);
        ::close(udp_fd);
        if (mid_fd >= 0) ::close(mid_fd);
        if (slow_fd >= 0) ::close(slow_fd);
        ::close(cam_fd);
        rtsp.Stop();
        sip.Stop();
    }
}

} // namespace

int main() {
    TestConfigRtspFields();
    TestRtspLifecycleAndOptions();
    TestDescribeOfflineAndOffChannel404();
    TestDescribeColdStartPendingAndSdp();
    TestDescribeColdStartTimeout504();
    TestDescribeAbandonedDisconnectAndIdleTimeout();
    TestRtspTcpInterleavedPlayFuaRtcpAndErrors();
    TestRtspTcpSlowClientIsolation();
    TestRtspUdpUnicastKeepaliveAndTimeout();
    TestGatewayAppRtspDisableAndPortConflictFailFast();
    TestMultiProtocolConcurrentShareSingleInviteAndTeardown();
    TestBlocker2UdpSkipsPendingGopAndPendingGopCapAndSpsChange();
    TestBlocker1DrainingHalfCloseErrorTeardownAndPendingFlood();
    TestRtspH265TcpFuUdpNextIrapSlowClientAndTeardown();
    TestRtspDualTrackAudioAndPeriodicRtcpSr();

    if (g_failures == 0) {
        std::printf("test_rtsp_server: ALL PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_rtsp_server: %d FAILURE(S)\n", g_failures);
    return 1;
}
