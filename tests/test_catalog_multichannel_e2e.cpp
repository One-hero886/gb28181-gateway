#include "app/gateway_app.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"
#include "sip/catalog.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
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

constexpr const char* kServerId = "34020000002000000001";
constexpr const char* kRealm = "3402000000";
constexpr const char* kNvr1 = "34020000001110000001";
constexpr const char* kCh1 = "34020000001310000001";
constexpr const char* kCh2 = "34020000001310000002";
constexpr const char* kCh3Off = "34020000001310000003";
constexpr const char* kIpcV1 = "34020000001320000099";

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
        if (n > 0) off += static_cast<size_t>(n);
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) ::usleep(1000);
        else break;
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
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
            break;
        }
    }
    return got_any;
}

std::string MakeRegister(const std::string& dev_id, uint16_t src_port, int cseq, uint32_t expires = 3600) {
    return "REGISTER sip:" + std::string(kServerId) + "@" + kRealm + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";branch=z9hG4bK-r-" + std::to_string(cseq) + "\r\n"
           "From: <sip:" + dev_id + "@" + kRealm + ">;tag=ft-" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + dev_id + "@" + kRealm + ">\r\n"
           "Call-ID: reg-" + dev_id + "\r\n"
           "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
           "Contact: <sip:" + dev_id + "@127.0.0.1:" + std::to_string(src_port) + ">\r\n"
           "Expires: " + std::to_string(expires) + "\r\n"
           "Content-Length: 0\r\n\r\n";
}

std::string MakeCatalogResp(const std::string& dev_id,
                            uint16_t src_port,
                            int cseq,
                            uint32_t sn,
                            size_t sum_num,
                            const std::vector<gb28181::ChannelInfo>& items) {
    std::string xml =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>" + std::to_string(sn) + "</SN>\r\n"
        "<DeviceID>" + dev_id + "</DeviceID>\r\n"
        "<SumNum>" + std::to_string(sum_num) + "</SumNum>\r\n"
        "<DeviceList Num=\"" + std::to_string(items.size()) + "\">\r\n";
    for (const auto& ch : items) {
        xml += "<Item>\r\n"
               "<DeviceID>" + ch.channel_id + "</DeviceID>\r\n"
               "<Name>" + ch.name + "</Name>\r\n"
               "<Status>" + ch.status + "</Status>\r\n"
               "</Item>\r\n";
    }
    xml += "</DeviceList>\r\n</Response>\r\n";
    return "MESSAGE sip:" + std::string(kServerId) + "@" + kRealm + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";branch=z9hG4bK-c-" + std::to_string(cseq) + "\r\n"
           "From: <sip:" + dev_id + "@" + kRealm + ">;tag=cat-" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + std::string(kServerId) + "@" + kRealm + ">\r\n"
           "Call-ID: cat-r-" + std::to_string(cseq) + "\r\n"
           "CSeq: " + std::to_string(cseq) + " MESSAGE\r\n"
           "Content-Type: Application/MANSCDP+xml\r\n"
           "Content-Length: " + std::to_string(xml.size()) + "\r\n\r\n" + xml;
}

std::vector<uint8_t> BuildRtpPacket(uint16_t seq, uint32_t ts_90k, uint32_t ssrc,
                                    const std::vector<uint8_t>& payload, bool marker) {
    std::vector<uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80u;
    pkt[1] = static_cast<uint8_t>((marker ? 0x80u : 0x00u) | 96u);
    pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
    pkt[3] = static_cast<uint8_t>(seq & 0xFFu);
    pkt[4] = static_cast<uint8_t>((ts_90k >> 24) & 0xFFu);
    pkt[5] = static_cast<uint8_t>((ts_90k >> 16) & 0xFFu);
    pkt[6] = static_cast<uint8_t>((ts_90k >> 8) & 0xFFu);
    pkt[7] = static_cast<uint8_t>(ts_90k & 0xFFu);
    pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
    pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
    pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
    pkt[11] = static_cast<uint8_t>(ssrc & 0xFFu);
    std::memcpy(pkt.data() + 12, payload.data(), payload.size());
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

void SendPsGopOverUdp(int fd, uint16_t dst_port, uint32_t ssrc, uint16_t& seq) {
    const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1F};
    const std::vector<uint8_t> pps = {0x68, 0xCB, 0x80, 0xCC, 0xB2};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x01, 0x02};
    const std::vector<uint8_t> p = {0x41, 0x9A, 0x01, 0x02};

    auto send_frame = [&](int64_t ms, const std::vector<uint8_t>& annexb, bool psm) {
        std::vector<uint8_t> ps;
        if (psm) {
            auto pack = gb28181_test::SpecC1PackHeader(0);
            auto psm_b = gb28181_test::SpecC1Psm();
            ps.insert(ps.end(), pack.begin(), pack.end());
            ps.insert(ps.end(), psm_b.begin(), psm_b.end());
        }
        auto pes = gb28181_test::BuildPes(0xE0, ms * 90LL, std::nullopt, annexb);
        ps.insert(ps.end(), pes.begin(), pes.end());
        auto rtp = BuildRtpPacket(seq++, static_cast<uint32_t>(ms * 90LL), ssrc, ps, true);
        SendUdp(fd, dst_port, rtp.data(), rtp.size());
    };
    send_frame(1000, MakeAnnexB({sps, pps, idr}), true);
    send_frame(1040, MakeAnnexB({p}), false);
    send_frame(1080, MakeAnnexB({p}), false);
}

std::string FetchHttpOnce(gb28181::EventLoop& loop, uint16_t http_port, const std::string& req) {
    int fd = CreateNonBlockingTcpClient(http_port);
    EXPECT_TRUE(fd >= 0);
    SendAllTcp(fd, req);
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

void RegisterNvrWithCatalog(gb28181::EventLoop& loop,
                            int nvr_fd,
                            uint16_t nvr_port,
                            uint16_t sip_port,
                            const std::string& nvr_id,
                            const std::vector<gb28181::ChannelInfo>& frag1,
                            const std::vector<gb28181::ChannelInfo>& frag2) {
    SendUdpStr(nvr_fd, sip_port, MakeRegister(nvr_id, nvr_port, 1));
    int resp_200 = 0;
    bool sent_cat = false;
    const size_t total = frag1.size() + frag2.size();
    auto poll = loop.RunEvery(5, [&]() {
        std::string raw;
        while (RecvUdpStr(nvr_fd, raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m)) continue;
            if (m.is_request && m.method == "MESSAGE" && !sent_cat) {
                SendUdpStr(nvr_fd, sip_port, gb28181::BuildSipResponse(m, 200, "OK", {}, "", "nvr-cat"));
                const auto sn_str = gb28181::ExtractXmlTag(m.body, "SN");
                const uint32_t sn = sn_str ? static_cast<uint32_t>(std::stoul(*sn_str)) : 1u;
                SendUdpStr(nvr_fd, sip_port, MakeCatalogResp(nvr_id, nvr_port, 10, sn, total, frag1));
                if (!frag2.empty()) {
                    SendUdpStr(nvr_fd, sip_port, MakeCatalogResp(nvr_id, nvr_port, 11, sn, total, frag2));
                }
                sent_cat = true;
            } else if (!m.is_request && m.status_code == 200 &&
                       m.GetHeader("cseq").value_or("").find("MESSAGE") != std::string_view::npos) {
                ++resp_200;
                const int expected = frag2.empty() ? 1 : 2;
                if (resp_200 >= expected) loop.Quit();
            }
        }
    });
    auto guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);
    EXPECT_TRUE(sent_cat);
    EXPECT_TRUE(resp_200 >= (frag2.empty() ? 1 : 2));
}

void RegisterV1IpcWithoutCatalog(gb28181::EventLoop& loop,
                                 int ipc_fd,
                                 uint16_t ipc_port,
                                 uint16_t sip_port,
                                 const std::string& ipc_id) {
    SendUdpStr(ipc_fd, sip_port, MakeRegister(ipc_id, ipc_port, 1));
    bool got_reg_200 = false;
    bool acked_cat = false;
    auto poll = loop.RunEvery(5, [&]() {
        std::string raw;
        while (RecvUdpStr(ipc_fd, raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m)) continue;
            if (!m.is_request && m.status_code == 200) {
                got_reg_200 = true;
            } else if (m.is_request && m.method == "MESSAGE") {
                SendUdpStr(ipc_fd, sip_port, gb28181::BuildSipResponse(m, 200, "OK", {}, "", "ipc-v1"));
                acked_cat = true;
            }
        }
        if (got_reg_200 && acked_cat) loop.Quit();
    });
    auto guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);
    EXPECT_TRUE(got_reg_200);
}

struct ActiveChannelMedia {
    std::string channel_id;
    uint16_t rtp_port{0};
    uint32_t ssrc{0};
    uint16_t seq{1};
    bool acked{false};
    bool pushed{false};
    bool got_bye{false};
};

// Case 1: 2 channels concurrent on distinct ports + OFF channel 404 (0 INVITE) + v1 IPC compatible
//         + /api/streams channels[] & channel_id + web/index.html + parent deregister cascade teardown.
void TestMultichannelConcurrentOff404V1FallbackApiAndCascade() {
    gb28181::EventLoop loop;
    gb28181::GatewayConfig cfg;
    cfg.sip_ip = "127.0.0.1";
    cfg.sip_port = 0;
    cfg.public_ip = "127.0.0.1";
    cfg.password = "";
    cfg.http_port = 0;
    cfg.rtsp_port = 0;
    cfg.rtp_port_min = 16200;
    cfg.rtp_port_max = 16220;
    cfg.invite_timeout_ms = 1000;
    cfg.upstream_timeout_ms = 2000;
    cfg.idle_timeout_ms = 200;

    gb28181::GatewayApp app(loop, cfg);
    std::string err;
    EXPECT_TRUE(app.Start(&err));
    const size_t initial_ports = app.available_rtp_ports();

    uint16_t nvr_port = 0;
    uint16_t ipc_port = 0;
    int nvr_fd = CreateUdpSocket(nvr_port);
    int ipc_fd = CreateUdpSocket(ipc_port);
    EXPECT_TRUE(nvr_fd >= 0 && ipc_fd >= 0);

    RegisterNvrWithCatalog(loop, nvr_fd, nvr_port, app.sip_port(), kNvr1,
                           {{kCh1, "Gate 1", "ON"}, {kCh3Off, "Offline 3", "OFF"}},
                           {{kCh2, "Lobby 2", "ON"}});
    RegisterV1IpcWithoutCatalog(loop, ipc_fd, ipc_port, app.sip_port(), kIpcV1);

    // 1a. OFF channel -> immediate 404 Not Found, 0 INVITE sent, 0 ports consumed!
    {
        const std::string resp_off = FetchHttpOnce(
            loop, app.http_port(),
            std::string("GET /live/") + kCh3Off + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_TRUE(resp_off.find("HTTP/1.1 404 Not Found\r\n") == 0);
        std::string unexpected;
        EXPECT_TRUE(!RecvUdpStr(nvr_fd, unexpected));
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.available_rtp_ports(), initial_ports);
    }

    // 1b. Concurrent pull of 2 NVR channels (kCh1, kCh2) + 1 v1 IPC (kIpcV1)
    int v_ch1 = CreateNonBlockingTcpClient(app.http_port());
    int v_ch2 = CreateNonBlockingTcpClient(app.http_port());
    int v_ipc = CreateNonBlockingTcpClient(app.http_port());
    SendAllTcp(v_ch1, std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
    SendAllTcp(v_ch2, std::string("GET /live/") + kCh2 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
    SendAllTcp(v_ipc, std::string("GET /live/") + kIpcV1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

    std::unordered_map<std::string, ActiveChannelMedia> nvr_calls; // call_id -> media
    ActiveChannelMedia ipc_media;
    std::string raw_ch1, raw_ch2, raw_ipc;
    bool eof_ch1 = false, eof_ch2 = false, eof_ipc = false;

    auto pump_streams = loop.RunEvery(10, [&]() {
        std::string raw;
        while (RecvUdpStr(nvr_fd, raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m) || !m.is_request) continue;
            const std::string cid(m.GetHeader("call-id").value_or(""));
            if (m.method == "INVITE" && nvr_calls.find(cid) == nvr_calls.end()) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(m.body, sdp)) {
                    const auto ch_id = gb28181::ExtractUriUser(m.request_uri).value_or("");
                    ActiveChannelMedia am;
                    am.channel_id = ch_id;
                    am.rtp_port = sdp.port;
                    am.ssrc = sdp.ssrc;
                    nvr_calls.emplace(cid, am);
                    const std::string ok_sdp = gb28181::BuildGbInviteSdp(kServerId, ch_id, "127.0.0.1", nvr_port, sdp.ssrc);
                    SendUdpStr(nvr_fd, app.sip_port(),
                               gb28181::BuildSipResponse(m, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ok_sdp, "nvr-" + ch_id));
                }
            } else if (m.method == "ACK") {
                auto it = nvr_calls.find(cid);
                if (it != nvr_calls.end()) it->second.acked = true;
            } else if (m.method == "BYE") {
                auto it = nvr_calls.find(cid);
                if (it != nvr_calls.end()) it->second.got_bye = true;
            }
        }
        while (RecvUdpStr(ipc_fd, raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m) || !m.is_request) continue;
            if (m.method == "INVITE" && ipc_media.rtp_port == 0) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(m.body, sdp)) {
                    ipc_media.channel_id = kIpcV1;
                    ipc_media.rtp_port = sdp.port;
                    ipc_media.ssrc = sdp.ssrc;
                    const std::string ok_sdp = gb28181::BuildGbInviteSdp(kServerId, kIpcV1, "127.0.0.1", ipc_port, sdp.ssrc);
                    SendUdpStr(ipc_fd, app.sip_port(),
                               gb28181::BuildSipResponse(m, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ok_sdp, "ipc-1"));
                }
            } else if (m.method == "ACK") {
                ipc_media.acked = true;
            }
        }

        for (auto& kv : nvr_calls) {
            if (kv.second.acked && !kv.second.pushed) {
                SendPsGopOverUdp(nvr_fd, kv.second.rtp_port, kv.second.ssrc, kv.second.seq);
                kv.second.pushed = true;
            }
        }
        if (ipc_media.acked && !ipc_media.pushed) {
            SendPsGopOverUdp(ipc_fd, ipc_media.rtp_port, ipc_media.ssrc, ipc_media.seq);
            ipc_media.pushed = true;
        }

        DrainTcp(v_ch1, raw_ch1, eof_ch1);
        DrainTcp(v_ch2, raw_ch2, eof_ch2);
        DrainTcp(v_ipc, raw_ipc, eof_ipc);

        if (raw_ch1.find("FLV") != std::string::npos &&
            raw_ch2.find("FLV") != std::string::npos &&
            raw_ipc.find("FLV") != std::string::npos) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(pump_streams);
    loop.CancelTimer(guard);

    EXPECT_EQ(nvr_calls.size(), 2u);
    std::set<uint16_t> used_ports;
    for (const auto& kv : nvr_calls) {
        used_ports.insert(kv.second.rtp_port);
        EXPECT_TRUE(kv.second.rtp_port != 0 && (kv.second.rtp_port % 2 == 0));
    }
    EXPECT_EQ(used_ports.size(), 2u); // 2 distinct even ports!
    EXPECT_TRUE(raw_ch1.find("HTTP/1.1 200 OK\r\n") == 0 && raw_ch1.find("FLV") != std::string::npos);
    EXPECT_TRUE(raw_ch2.find("HTTP/1.1 200 OK\r\n") == 0 && raw_ch2.find("FLV") != std::string::npos);
    EXPECT_TRUE(raw_ipc.find("HTTP/1.1 200 OK\r\n") == 0 && raw_ipc.find("FLV") != std::string::npos);
    EXPECT_EQ(app.active_stream_count(), 3u);
    EXPECT_EQ(app.available_rtp_ports(), initial_ports - 3u);

    // 1c. Verify GET /api/streams exposes devices[].channels[] and streams[].channel_id + device_id
    const std::string api = FetchHttpOnce(loop, app.http_port(),
                                          "GET /api/streams HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(api.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(api.find("\"channels\":[") != std::string::npos);
    EXPECT_TRUE(api.find(std::string("\"channel_id\":\"") + kCh1 + "\"") != std::string::npos);
    EXPECT_TRUE(api.find(std::string("\"channel_id\":\"") + kCh2 + "\"") != std::string::npos);
    EXPECT_TRUE(api.find(std::string("\"channel_id\":\"") + kCh3Off + "\"") != std::string::npos);
    EXPECT_TRUE(api.find("\"name\":\"Gate 1\"") != std::string::npos);
    EXPECT_TRUE(api.find("\"status\":\"OFF\"") != std::string::npos);
    EXPECT_TRUE(api.find(std::string("\"device_id\":\"") + kNvr1 + "\",\"channel_id\":\"" + kCh1 + "\"") != std::string::npos);

    // 1d. Verify GET / serves channel-aware web/index.html without innerHTML XSS
    const std::string idx = FetchHttpOnce(loop, app.http_port(),
                                          "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(idx.find("HTTP/1.1 200 OK\r\n") == 0);
    EXPECT_TRUE(idx.find("channels") != std::string::npos);
    EXPECT_TRUE(idx.find("innerHTML") == std::string::npos);

    // 1e. Parent NVR deregisters (Expires=0) -> BOTH kCh1 & kCh2 torn down + BYE + ports reclaimed; kIpcV1 unaffected!
    SendUdpStr(nvr_fd, app.sip_port(), MakeRegister(kNvr1, nvr_port, 2, 0));
    auto off_poll = loop.RunEvery(10, [&]() {
        std::string raw;
        while (RecvUdpStr(nvr_fd, raw)) {
            gb28181::SipMessage m;
            if (gb28181::ParseSipMessage(raw, m) && m.is_request && m.method == "BYE") {
                const std::string cid(m.GetHeader("call-id").value_or(""));
                auto it = nvr_calls.find(cid);
                if (it != nvr_calls.end()) it->second.got_bye = true;
            }
        }
        DrainTcp(v_ch1, raw_ch1, eof_ch1);
        DrainTcp(v_ch2, raw_ch2, eof_ch2);
        DrainTcp(v_ipc, raw_ipc, eof_ipc);
        int bye_count = 0;
        for (const auto& kv : nvr_calls) if (kv.second.got_bye) ++bye_count;
        if (bye_count == 2 && eof_ch1 && eof_ch2 && app.active_stream_count() == 1u) {
            loop.Quit();
        }
    });
    auto off_guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(off_poll);
    loop.CancelTimer(off_guard);

    int bye_count = 0;
    for (const auto& kv : nvr_calls) if (kv.second.got_bye) ++bye_count;
    EXPECT_EQ(bye_count, 2);
    EXPECT_TRUE(eof_ch1);
    EXPECT_TRUE(eof_ch2);
    EXPECT_TRUE(!eof_ipc); // Unrelated v1 IPC stream stays alive!
    EXPECT_EQ(app.active_stream_count(), 1u);
    EXPECT_EQ(app.available_rtp_ports(), initial_ports - 1u);

    // Close v1 IPC viewer -> idle timeout -> 100% port reclamation
    ::close(v_ipc);
    v_ipc = -1;
    auto fin_poll = loop.RunEvery(10, [&]() {
        if (app.active_stream_count() == 0) loop.Quit();
    });
    auto fin_guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(fin_poll);
    loop.CancelTimer(fin_guard);

    EXPECT_EQ(app.active_stream_count(), 0u);
    EXPECT_EQ(app.available_rtp_ports(), initial_ports);

    ::close(v_ch1);
    ::close(v_ch2);
    ::close(nvr_fd);
    ::close(ipc_fd);
    app.Stop();
}

// Case 2: Parent NVR keepalive timeout offline AND superseded re-REGISTER both destroy 2 child streams
//         and reclaim 100% of RTP ports.
void TestParentTimeoutAndSupersedeCascadeReclaim() {
    auto run_cascade = [](bool test_supersede) {
        gb28181::EventLoop loop;
        gb28181::GatewayConfig cfg;
        cfg.sip_ip = "127.0.0.1";
        cfg.sip_port = 0;
        cfg.public_ip = "127.0.0.1";
        cfg.password = "";
        cfg.http_port = 0;
        cfg.rtsp_port = 0;
        cfg.rtp_port_min = 16300;
        cfg.rtp_port_max = 16320;
        cfg.keepalive_timeout_ms = test_supersede ? 5000 : 220;
        cfg.invite_timeout_ms = 2000;
        cfg.upstream_timeout_ms = 2000;
        cfg.idle_timeout_ms = 200;

        gb28181::GatewayApp app(loop, cfg);
        EXPECT_TRUE(app.Start());
        const size_t initial_ports = app.available_rtp_ports();

        uint16_t nvr_port = 0;
        uint16_t nvr_new_port = 0;
        int nvr_fd = CreateUdpSocket(nvr_port);
        int nvr_new_fd = CreateUdpSocket(nvr_new_port);

        RegisterNvrWithCatalog(loop, nvr_fd, nvr_port, app.sip_port(), kNvr1,
                               {{kCh1, "C1", "ON"}, {kCh2, "C2", "ON"}}, {});

        int v1 = CreateNonBlockingTcpClient(app.http_port());
        int v2 = CreateNonBlockingTcpClient(app.http_port());
        SendAllTcp(v1, std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
        SendAllTcp(v2, std::string("GET /live/") + kCh2 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

        std::string r1, r2;
        bool eof1 = false, eof2 = false;
        int invites = 0;
        bool triggered_supersede = false;

        auto poll = loop.RunEvery(10, [&]() {
            std::string raw;
            while (RecvUdpStr(nvr_fd, raw)) {
                gb28181::SipMessage m;
                if (gb28181::ParseSipMessage(raw, m) && m.is_request && m.method == "INVITE") {
                    ++invites;
                }
            }
            if (test_supersede && !triggered_supersede && app.active_stream_count() == 2u) {
                triggered_supersede = true;
                SendUdpStr(nvr_new_fd, app.sip_port(), MakeRegister(kNvr1, nvr_new_port, 2, 3600));
            }
            DrainTcp(v1, r1, eof1);
            DrainTcp(v2, r2, eof2);
            if (invites >= 2 && eof1 && eof2 && app.active_stream_count() == 0u) {
                loop.Quit();
            }
        });
        auto guard = loop.RunAfter(1800, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);

        EXPECT_TRUE(invites >= 2);
        EXPECT_TRUE(eof1 && eof2);
        EXPECT_EQ(app.active_stream_count(), 0u);
        EXPECT_EQ(app.available_rtp_ports(), initial_ports);

        ::close(v1);
        ::close(v2);
        ::close(nvr_fd);
        ::close(nvr_new_fd);
        app.Stop();
    };

    run_cascade(/*test_supersede=*/false); // Keepalive timeout offline -> 2 streams destroyed + 100% port reclaim
    run_cascade(/*test_supersede=*/true);  // Superseded by new peer -> 2 streams destroyed + 100% port reclaim
}

// Case 3: Catalog refresh marks a streaming channel OFF and removes another channel ->
//         BOTH active streams are immediately torn down (BYE + viewer EOF + 100% port reclaim),
//         and subsequent pull returns 404 (not reusing any stale IdleWait session).
void TestCatalogRefreshOffAndRemovalTeardown() {
    gb28181::EventLoop loop;
    gb28181::GatewayConfig cfg;
    cfg.sip_ip = "127.0.0.1";
    cfg.sip_port = 0;
    cfg.public_ip = "127.0.0.1";
    cfg.password = "";
    cfg.http_port = 0;
    cfg.rtsp_port = 0;
    cfg.rtp_port_min = 16400;
    cfg.rtp_port_max = 16420;
    cfg.invite_timeout_ms = 2000;
    cfg.upstream_timeout_ms = 2000;
    cfg.idle_timeout_ms = 5000; // long IdleWait to prove OFF teardown beats IdleWait!

    gb28181::GatewayApp app(loop, cfg);
    EXPECT_TRUE(app.Start());
    const size_t initial_ports = app.available_rtp_ports();

    uint16_t nvr_port = 0;
    int nvr_fd = CreateUdpSocket(nvr_port);
    RegisterNvrWithCatalog(loop, nvr_fd, nvr_port, app.sip_port(), kNvr1,
                           {{kCh1, "C1", "ON"}, {kCh2, "C2", "ON"}}, {});

    // Start streaming kCh1 (stays Streaming) and kCh2 (viewer closes -> enters IdleWait).
    int v1 = CreateNonBlockingTcpClient(app.http_port());
    int v2 = CreateNonBlockingTcpClient(app.http_port());
    SendAllTcp(v1, std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");
    SendAllTcp(v2, std::string("GET /live/") + kCh2 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n");

    std::unordered_map<std::string, ActiveChannelMedia> calls;
    std::string r1, r2;
    bool eof1 = false, eof2 = false;
    bool entered_idle_and_refreshed = false;
    int byes = 0;

    auto poll = loop.RunEvery(10, [&]() {
        std::string raw;
        while (RecvUdpStr(nvr_fd, raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m) || !m.is_request) continue;
            const std::string cid(m.GetHeader("call-id").value_or(""));
            if (m.method == "INVITE" && calls.find(cid) == calls.end()) {
                gb28181::GbSdpInfo sdp;
                if (gb28181::ParseGbSdp(m.body, sdp)) {
                    const auto ch_id = gb28181::ExtractUriUser(m.request_uri).value_or("");
                    ActiveChannelMedia am;
                    am.channel_id = ch_id;
                    am.rtp_port = sdp.port;
                    am.ssrc = sdp.ssrc;
                    calls.emplace(cid, am);
                    const std::string ok_sdp = gb28181::BuildGbInviteSdp(kServerId, ch_id, "127.0.0.1", nvr_port, sdp.ssrc);
                    SendUdpStr(nvr_fd, app.sip_port(),
                               gb28181::BuildSipResponse(m, 200, "OK", {{"Content-Type", "APPLICATION/SDP"}}, ok_sdp, "t-" + ch_id));
                }
            } else if (m.method == "ACK") {
                auto it = calls.find(cid);
                if (it != calls.end()) it->second.acked = true;
            } else if (m.method == "BYE") {
                ++byes;
            }
        }
        for (auto& kv : calls) {
            if (kv.second.acked && !kv.second.pushed) {
                SendPsGopOverUdp(nvr_fd, kv.second.rtp_port, kv.second.ssrc, kv.second.seq);
                kv.second.pushed = true;
            }
        }
        DrainTcp(v1, r1, eof1);
        if (v2 >= 0) DrainTcp(v2, r2, eof2);

        if (!entered_idle_and_refreshed &&
            r1.find("FLV") != std::string::npos &&
            r2.find("FLV") != std::string::npos) {
            // Put kCh2 into IdleWait by closing its viewer, then send Catalog update: kCh1=OFF, kCh2 removed!
            ::close(v2);
            v2 = -1;
            SendUdpStr(nvr_fd, app.sip_port(),
                       MakeCatalogResp(kNvr1, nvr_port, 99, 777, 1, {{kCh1, "C1", "OFF"}}));
            entered_idle_and_refreshed = true;
        }
        if (entered_idle_and_refreshed && eof1 && byes >= 2 && app.active_stream_count() == 0u) {
            loop.Quit();
        }
    });
    auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(guard);

    EXPECT_TRUE(entered_idle_and_refreshed);
    EXPECT_TRUE(eof1);
    EXPECT_TRUE(byes >= 2);
    EXPECT_EQ(app.active_stream_count(), 0u);
    EXPECT_EQ(app.available_rtp_ports(), initial_ports);

    // Subsequent pulls on BOTH kCh1 (OFF) and kCh2 (removed) MUST return 404 immediately!
    EXPECT_TRUE(FetchHttpOnce(loop, app.http_port(),
                              std::string("GET /live/") + kCh1 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    .find("HTTP/1.1 404 ") == 0);
    EXPECT_TRUE(FetchHttpOnce(loop, app.http_port(),
                              std::string("GET /live/") + kCh2 + ".flv HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    .find("HTTP/1.1 404 ") == 0);

    ::close(v1);
    if (v2 >= 0) ::close(v2);
    ::close(nvr_fd);
    app.Stop();
}

} // namespace

int main() {
    TestMultichannelConcurrentOff404V1FallbackApiAndCascade();
    TestParentTimeoutAndSupersedeCascadeReclaim();
    TestCatalogRefreshOffAndRemovalTeardown();

    if (g_failures == 0) {
        std::printf("ALL test_catalog_multichannel_e2e PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_catalog_multichannel_e2e FAILED with %d failure(s)\n", g_failures);
    return 1;
}
