#include "reactor/event_loop.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cstdint>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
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

const std::string kDev1 = "34020000001320000001";
const std::string kServerId = "34020000002000000001";
const std::string kRealm = "3402000000";
const std::string kPublicIp = "203.0.113.10";

class UdpPeer {
public:
    UdpPeer() {
        fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port_ = ::ntohs(addr.sin_port);
        }
    }
    ~UdpPeer() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    int fd() const { return fd_; }
    uint16_t port() const { return port_; }

    bool SendTo(uint16_t dst_port, const std::string& data) const {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        dst.sin_port = ::htons(dst_port);
        const ssize_t n = ::sendto(fd_, data.data(), data.size(), 0,
                                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        return n == static_cast<ssize_t>(data.size());
    }

    bool TryRecv(std::string& out) const {
        char buf[65536];
        const ssize_t n = ::recvfrom(fd_, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n <= 0) {
            return false;
        }
        out.assign(buf, static_cast<size_t>(n));
        return true;
    }

private:
    int fd_{-1};
    uint16_t port_{0};
};

bool RecvOneSip(gb28181::EventLoop& loop,
                const UdpPeer& peer,
                gb28181::SipMessage& out,
                uint64_t timeout_ms = 400) {
    bool got = false;
    std::string raw;
    auto t = loop.RunAfter(timeout_ms, [&]() { loop.Quit(); });
    loop.AddFd(peer.fd(), EPOLLIN, [&](uint32_t) {
        if (peer.TryRecv(raw)) {
            got = true;
            loop.Quit();
        }
    });
    loop.Run();
    loop.DelFd(peer.fd());
    loop.CancelTimer(t);
    if (!got) {
        return false;
    }
    return gb28181::ParseSipMessage(raw, out);
}

bool RegisterDevice(gb28181::EventLoop& loop,
                    const UdpPeer& cam,
                    uint16_t server_port,
                    const std::string& dev_id,
                    int cseq = 1) {
    const std::string req =
        "REGISTER sip:" + kServerId + "@" + kRealm + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-reg-" + std::to_string(cseq) + "\r\n"
        "From: <sip:" + dev_id + "@" + kRealm + ">;tag=reg-ft-" + std::to_string(cseq) + "\r\n"
        "To: <sip:" + dev_id + "@" + kRealm + ">\r\n"
        "Call-ID: reg-call-" + dev_id + "\r\n"
        "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
        "Contact: <sip:" + dev_id + "@192.168.1.99:5060>\r\n"
        "Expires: 3600\r\n"
        "Content-Length: 0\r\n\r\n";
    if (!cam.SendTo(server_port, req)) {
        return false;
    }
    gb28181::SipMessage resp;
    if (!RecvOneSip(loop, cam, resp) || resp.status_code != 200) {
        return false;
    }
    // Ack server's automatic MESSAGE (Query Catalog) so v1 INVITE tests start with a clean UDP socket.
    gb28181::SipMessage cat;
    if (RecvOneSip(loop, cam, cat, 100) && cat.is_request && cat.method == "MESSAGE") {
        cam.SendTo(server_port, gb28181::BuildSipResponse(cat, 200, "OK", {}, "", "v1-cat"));
    }
    return true;
}

// 1. Spec A3: GB28181 SDP formatting/parsing + 10-digit decimal y= <-> uint32_t SSRC
void TestGbSdpAndSsrcA3() {
    EXPECT_EQ(gb28181::FormatGbSsrc(100000001u), std::string("0100000001"));
    EXPECT_EQ(gb28181::FormatGbSsrc(0u), std::string("0000000000"));
    EXPECT_EQ(gb28181::FormatGbSsrc(0x05F5E101u), std::string("0100000001"));

    uint32_t ssrc = 0;
    EXPECT_TRUE(gb28181::ParseGbSsrc("0100000001", ssrc));
    EXPECT_EQ(ssrc, 100000001u);
    EXPECT_EQ(ssrc, 0x05F5E101u);

    // Reject non-10-digit, non-numeric, or uint32 overflow (> 4294967295)
    EXPECT_TRUE(!gb28181::ParseGbSsrc("100000001", ssrc));
    EXPECT_TRUE(!gb28181::ParseGbSsrc("01000000001", ssrc));
    EXPECT_TRUE(!gb28181::ParseGbSsrc("010000000A", ssrc));
    EXPECT_TRUE(!gb28181::ParseGbSsrc("4294967296", ssrc));
    EXPECT_TRUE(gb28181::ParseGbSsrc("4294967295", ssrc));
    EXPECT_EQ(ssrc, 0xFFFFFFFFu);

    const std::string sdp = gb28181::BuildGbInviteSdp(kServerId, kDev1, kPublicIp, 10000, 0x05F5E101u);
    EXPECT_TRUE(sdp.find("v=0\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("o=" + kServerId + " 0 0 IN IP4 " + kPublicIp + "\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("s=Play\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("u=" + kDev1 + ":0\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("c=IN IP4 " + kPublicIp + "\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("t=0 0\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("m=video 10000 RTP/AVP 96\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=recvonly\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("a=rtpmap:96 PS/90000\r\n") != std::string::npos);
    EXPECT_TRUE(sdp.find("y=0100000001\r\n") != std::string::npos);

    gb28181::GbSdpInfo info;
    EXPECT_TRUE(gb28181::ParseGbSdp(sdp, info));
    EXPECT_EQ(info.session_name, std::string("Play"));
    EXPECT_EQ(info.uri, kDev1 + ":0");
    EXPECT_EQ(info.ip, kPublicIp);
    EXPECT_EQ(info.port, static_cast<uint16_t>(10000));
    EXPECT_EQ(info.payload_type, static_cast<uint8_t>(96));
    EXPECT_EQ(info.codec, std::string("PS"));
    EXPECT_EQ(info.clock_rate, 90000u);
    EXPECT_TRUE(info.has_ssrc);
    EXPECT_EQ(info.ssrc, 0x05F5E101u);
    EXPECT_EQ(info.direction, std::string("recvonly"));

    // Real camera 200 OK SDP fixture with overridden y= SSRC
    const std::string cam_sdp =
        "v=0\r\n"
        "o=34020000001320000001 0 0 IN IP4 192.168.1.99\r\n"
        "s=Play\r\n"
        "c=IN IP4 192.168.1.99\r\n"
        "t=0 0\r\n"
        "m=video 30000 RTP/AVP 96\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 PS/90000\r\n"
        "y=0100009999\r\n";
    gb28181::GbSdpInfo cam_info;
    EXPECT_TRUE(gb28181::ParseGbSdp(cam_sdp, cam_info));
    EXPECT_EQ(cam_info.ip, std::string("192.168.1.99"));
    EXPECT_EQ(cam_info.port, static_cast<uint16_t>(30000));
    EXPECT_EQ(cam_info.direction, std::string("sendonly"));
    EXPECT_TRUE(cam_info.has_ssrc);
    EXPECT_EQ(cam_info.ssrc, 100009999u);

    // Multi-media SDP (m=video followed by m=audio) must NOT overwrite video metadata; m=video 0 rejected
    const std::string multi_sdp =
        "v=0\r\n"
        "o=cam 0 0 IN IP4 10.0.0.5\r\n"
        "s=Play\r\n"
        "c=IN IP4 10.0.0.5\r\n"
        "t=0 0\r\n"
        "m=video 20000 RTP/AVP 96\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 PS/90000\r\n"
        "m=audio 20002 RTP/AVP 8\r\n"
        "c=IN IP4 10.0.0.99\r\n"
        "a=recvonly\r\n"
        "a=rtpmap:8 PCMA/8000\r\n"
        "y=0100000001\r\n";
    gb28181::GbSdpInfo multi_info;
    EXPECT_TRUE(gb28181::ParseGbSdp(multi_sdp, multi_info));
    EXPECT_EQ(multi_info.ip, std::string("10.0.0.5"));
    EXPECT_EQ(multi_info.port, static_cast<uint16_t>(20000));
    EXPECT_EQ(multi_info.codec, std::string("PS"));
    EXPECT_EQ(multi_info.clock_rate, 90000u);
    EXPECT_EQ(multi_info.direction, std::string("sendonly"));
    EXPECT_TRUE(multi_info.has_ssrc);

    const std::string rejected_sdp =
        "v=0\r\nc=IN IP4 10.0.0.5\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n";
    gb28181::GbSdpInfo rej_info;
    EXPECT_TRUE(!gb28181::ParseGbSdp(rejected_sdp, rej_info));
}

// 2. Full INVITE -> 100 -> 200 OK (LAN Contact + SSRC override) -> ACK -> 200 OK retransmit -> BYE + idempotency
void TestInviteDialogFlowSsrcOverrideAndPeerRouting() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.server_id = kServerId;
    cfg.public_ip = kPublicIp;
    cfg.password = "";
    cfg.invite_t1_ms = 50;

    int ok_count = 0;
    gb28181::SipDialog ok_dialog;
    gb28181::SipServer server(loop, cfg);
    server.SetOnInviteOk([&](const std::string& call_id, const gb28181::SipDialog& d) {
        ++ok_count;
        ok_dialog = d;
        EXPECT_EQ(call_id, std::string("call-flow-1"));
    });
    EXPECT_TRUE(server.Start());

    UdpPeer cam;
    EXPECT_TRUE(RegisterDevice(loop, cam, server.local_port(), kDev1, 1));

    // Send INVITE
    EXPECT_TRUE(server.SendInvite(kDev1, 10000, 100000001u, "call-flow-1", 1));
    // Edge Case 1: duplicate SendInvite with same (call_id, cseq) is idempotent (no second packet)
    EXPECT_TRUE(server.SendInvite(kDev1, 10000, 100000001u, "call-flow-1", 1));

    gb28181::SipMessage inv;
    EXPECT_TRUE(RecvOneSip(loop, cam, inv));
    EXPECT_TRUE(inv.is_request);
    EXPECT_EQ(inv.method, std::string("INVITE"));
    EXPECT_TRUE(inv.GetHeader("subject").has_value());
    if (auto subj = inv.GetHeader("subject")) {
        EXPECT_EQ(std::string(*subj), kDev1 + ":0100000001," + kServerId + ":0");
    }
    EXPECT_TRUE(inv.GetHeader("contact").has_value());
    if (auto ct = inv.GetHeader("contact")) {
        EXPECT_TRUE(ct->find(kPublicIp) != std::string_view::npos);
        EXPECT_TRUE(ct->find(kServerId) != std::string_view::npos);
    }
    gb28181::GbSdpInfo inv_sdp;
    EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, inv_sdp));
    EXPECT_EQ(inv_sdp.ip, kPublicIp);
    EXPECT_EQ(inv_sdp.port, static_cast<uint16_t>(10000));
    EXPECT_EQ(inv_sdp.ssrc, 100000001u);

    // Ensure no immediate duplicate INVITE was sent from the second SendInvite call
    std::string extra;
    EXPECT_TRUE(!cam.TryRecv(extra));

    // Device sends 100 Trying -> stops Timer A retransmissions
    const std::string trying = gb28181::BuildSipResponse(inv, 100, "Trying");
    EXPECT_TRUE(cam.SendTo(server.local_port(), trying));

    // Wait > 2 * T1 (120ms) and verify NO retransmitted INVITE arrives after 100 Trying
    int stray_packets = 0;
    auto wait_t = loop.RunAfter(120, [&]() { loop.Quit(); });
    loop.AddFd(cam.fd(), EPOLLIN, [&](uint32_t) {
        std::string tmp;
        while (cam.TryRecv(tmp)) {
            ++stray_packets;
        }
    });
    loop.Run();
    loop.DelFd(cam.fd());
    loop.CancelTimer(wait_t);
    EXPECT_EQ(stray_packets, 0);
    EXPECT_EQ(ok_count, 0);

    // Device replies 200 OK with private LAN IP in Contact AND different y= SSRC (0100009999)
    const std::string cam_sdp =
        "v=0\r\n"
        "o=" + kDev1 + " 0 0 IN IP4 192.168.1.99\r\n"
        "s=Play\r\n"
        "c=IN IP4 192.168.1.99\r\n"
        "t=0 0\r\n"
        "m=video 30000 RTP/AVP 96\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 PS/90000\r\n"
        "y=0100009999\r\n";
    const std::string ok_resp = gb28181::BuildSipResponse(
        inv, 200, "OK",
        {{"Contact", "<sip:" + kDev1 + "@192.168.1.99:5060>"},
         {"Content-Type", "APPLICATION/SDP"}},
        cam_sdp, "cam-tag-42");
    EXPECT_TRUE(cam.SendTo(server.local_port(), ok_resp));

    // Gateway MUST immediately send ACK to registered source peer (cam), NOT 192.168.1.99
    gb28181::SipMessage ack;
    EXPECT_TRUE(RecvOneSip(loop, cam, ack));
    EXPECT_TRUE(ack.is_request);
    EXPECT_EQ(ack.method, std::string("ACK"));
    EXPECT_EQ(std::string(ack.GetHeader("call-id").value_or("")), std::string("call-flow-1"));
    EXPECT_EQ(std::string(ack.GetHeader("cseq").value_or("")), std::string("1 ACK"));
    const auto ack_to_tag = gb28181::ExtractHeaderParam(ack.GetHeader("to").value_or(""), "tag");
    EXPECT_TRUE(ack_to_tag.has_value() && *ack_to_tag == "cam-tag-42");

    // OnInviteOk fired once with updated device SSRC (100009999)
    EXPECT_EQ(ok_count, 1);
    EXPECT_EQ(ok_dialog.to_tag, std::string("cam-tag-42"));
    EXPECT_EQ(ok_dialog.ssrc, 100009999u);
    EXPECT_EQ(ok_dialog.peer_port, cam.port());

    // Retransmitted 200 OK -> gateway idempotently re-sends ACK without re-firing OnInviteOk
    EXPECT_TRUE(cam.SendTo(server.local_port(), ok_resp));
    gb28181::SipMessage ack2;
    EXPECT_TRUE(RecvOneSip(loop, cam, ack2));
    EXPECT_EQ(ack2.method, std::string("ACK"));
    EXPECT_EQ(ok_count, 1);

    // SendBye -> routed to registered peer (cam), NOT 192.168.1.99; second SendBye is idempotent no-op
    EXPECT_TRUE(server.SendBye("call-flow-1"));
    gb28181::SipMessage bye;
    EXPECT_TRUE(RecvOneSip(loop, cam, bye));
    EXPECT_TRUE(bye.is_request);
    EXPECT_EQ(bye.method, std::string("BYE"));
    EXPECT_EQ(std::string(bye.GetHeader("call-id").value_or("")), std::string("call-flow-1"));
    EXPECT_EQ(std::string(bye.GetHeader("cseq").value_or("")), std::string("2 BYE"));
    const auto bye_to_tag = gb28181::ExtractHeaderParam(bye.GetHeader("to").value_or(""), "tag");
    EXPECT_TRUE(bye_to_tag.has_value() && *bye_to_tag == "cam-tag-42");

    EXPECT_TRUE(!server.SendBye("call-flow-1"));
    server.Stop();
}

// 3. SIP Timer A exponential backoff retransmit (same Via branch & CSeq until 1xx)
void TestInviteTimerARetransmitBackoff() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.server_id = kServerId;
    cfg.public_ip = kPublicIp;
    cfg.password = "";
    cfg.invite_t1_ms = 35; // 35ms, then 70ms, then 140ms

    gb28181::SipServer server(loop, cfg);
    EXPECT_TRUE(server.Start());

    UdpPeer cam;
    EXPECT_TRUE(RegisterDevice(loop, cam, server.local_port(), kDev1, 1));

    EXPECT_TRUE(server.SendInvite(kDev1, 10002, 100000002u, "call-timer-a", 1));

    std::vector<gb28181::SipMessage> invites;
    std::vector<uint64_t> recv_ts;
    auto guard = loop.RunAfter(500, [&]() { loop.Quit(); });
    loop.AddFd(cam.fd(), EPOLLIN, [&](uint32_t) {
        std::string raw;
        while (cam.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (gb28181::ParseSipMessage(raw, m) && m.is_request && m.method == "INVITE") {
                invites.push_back(std::move(m));
                recv_ts.push_back(gb28181::EventLoop::NowMs());
                if (invites.size() >= 3) {
                    loop.Quit();
                }
            }
        }
    });
    loop.Run();
    loop.DelFd(cam.fd());
    loop.CancelTimer(guard);

    EXPECT_EQ(invites.size(), static_cast<size_t>(3));
    if (invites.size() == 3) {
        // Exact same Via branch, Call-ID, and CSeq across retransmits
        const auto b0 = gb28181::ExtractHeaderParam(invites[0].GetHeader("via").value_or(""), "branch");
        const auto b1 = gb28181::ExtractHeaderParam(invites[1].GetHeader("via").value_or(""), "branch");
        const auto b2 = gb28181::ExtractHeaderParam(invites[2].GetHeader("via").value_or(""), "branch");
        EXPECT_TRUE(b0.has_value() && b1.has_value() && b2.has_value());
        if (b0 && b1 && b2) {
            EXPECT_EQ(*b0, *b1);
            EXPECT_EQ(*b1, *b2);
        }
        EXPECT_EQ(std::string(invites[0].GetHeader("cseq").value_or("")),
                  std::string(invites[2].GetHeader("cseq").value_or("")));
        const uint64_t gap1 = recv_ts[1] - recv_ts[0];
        const uint64_t gap2 = recv_ts[2] - recv_ts[1];
        EXPECT_TRUE(gap1 >= 25);
        EXPECT_TRUE(gap2 >= gap1 + 15); // Exponential backoff: ~70ms > ~35ms
    }

    // Cancelling via SendBye before 200 OK sends RFC 3261 CANCEL with matching Via branch and CSeq
    EXPECT_TRUE(server.SendBye("call-timer-a"));
    gb28181::SipMessage cancel_req;
    EXPECT_TRUE(RecvOneSip(loop, cam, cancel_req));
    EXPECT_TRUE(cancel_req.is_request);
    EXPECT_EQ(cancel_req.method, std::string("CANCEL"));
    EXPECT_EQ(std::string(cancel_req.GetHeader("cseq").value_or("")), std::string("1 CANCEL"));
    if (!invites.empty()) {
        const auto inv_b = gb28181::ExtractHeaderParam(invites[0].GetHeader("via").value_or(""), "branch");
        const auto can_b = gb28181::ExtractHeaderParam(cancel_req.GetHeader("via").value_or(""), "branch");
        EXPECT_TRUE(inv_b.has_value() && can_b.has_value() && *inv_b == *can_b);
    }
    server.Stop();
}

// 4. 4xx/5xx failure ACK + single callback, Device-initiated BYE -> 200 OK + single callback, Superseded callback
void TestFailureDeviceByeAndSuperseded() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.server_id = kServerId;
    cfg.public_ip = kPublicIp;
    cfg.password = "";
    cfg.invite_t1_ms = 200;

    int fail_count = 0;
    int fail_code = 0;
    int bye_count = 0;
    int offline_count = 0;
    int superseded_count = 0;

    gb28181::SipServer server(loop, cfg, [&](const std::string&) { ++offline_count; });
    server.SetOnInviteFailed([&](const std::string& call_id, int code) {
        ++fail_count;
        fail_code = code;
        EXPECT_EQ(call_id, std::string("call-486"));
    });
    server.SetOnDialogBye([&](const std::string& call_id) {
        ++bye_count;
        EXPECT_EQ(call_id, std::string("call-dev-bye"));
    });
    server.SetOnDeviceSuperseded([&](const std::string& dev_id) {
        ++superseded_count;
        EXPECT_EQ(dev_id, kDev1);
    });
    EXPECT_TRUE(server.Start());

    UdpPeer cam;
    EXPECT_TRUE(RegisterDevice(loop, cam, server.local_port(), kDev1, 1));

    // A) Device replies 486 Busy Here -> gateway sends ACK and fires OnInviteFailed ONCE
    EXPECT_TRUE(server.SendInvite(kDev1, 10004, 100000004u, "call-486", 1));
    gb28181::SipMessage inv1;
    EXPECT_TRUE(RecvOneSip(loop, cam, inv1));
    const std::string resp486 = gb28181::BuildSipResponse(inv1, 486, "Busy Here", {}, "", "err-tag-1");
    EXPECT_TRUE(cam.SendTo(server.local_port(), resp486));

    gb28181::SipMessage err_ack;
    EXPECT_TRUE(RecvOneSip(loop, cam, err_ack));
    EXPECT_EQ(err_ack.method, std::string("ACK"));
    EXPECT_EQ(std::string(err_ack.GetHeader("cseq").value_or("")), std::string("1 ACK"));
    EXPECT_EQ(fail_count, 1);
    EXPECT_EQ(fail_code, 486);

    // Duplicate 486 must NOT fire OnInviteFailed a second time
    EXPECT_TRUE(cam.SendTo(server.local_port(), resp486));
    auto drain = loop.RunAfter(40, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(drain);
    EXPECT_EQ(fail_count, 1);

    // B) Device initiates BYE on established dialog -> wrong-tag BYE gets 481, valid BYE gets 200 OK once
    EXPECT_TRUE(server.SendInvite(kDev1, 10006, 100000006u, "call-dev-bye", 1));
    gb28181::SipMessage inv2;
    EXPECT_TRUE(RecvOneSip(loop, cam, inv2));

    // Wrong Via branch 200 OK must be ignored (no ACK)
    const std::string bad_branch_ok =
        "SIP/2.0 200 OK\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bK-wrong-branch\r\n"
        "From: " + std::string(inv2.GetHeader("from").value_or("")) + "\r\n"
        "To: " + std::string(inv2.GetHeader("to").value_or("")) + ";tag=spoof-tag\r\n"
        "Call-ID: call-dev-bye\r\n"
        "CSeq: 1 INVITE\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(cam.SendTo(server.local_port(), bad_branch_ok));
    gb28181::SipMessage dummy_ack;
    EXPECT_TRUE(!RecvOneSip(loop, cam, dummy_ack, 40));

    const std::string ok2 = gb28181::BuildSipResponse(inv2, 200, "OK", {}, "", "cam-bye-tag");
    EXPECT_TRUE(cam.SendTo(server.local_port(), ok2));
    gb28181::SipMessage ack2;
    EXPECT_TRUE(RecvOneSip(loop, cam, ack2));
    EXPECT_EQ(ack2.method, std::string("ACK"));

    // Forked/spoofed 200 OK with different To tag after confirmed must be ignored (cannot poison to_tag)
    const std::string forked_ok = gb28181::BuildSipResponse(inv2, 200, "OK", {}, "", "evil-fork-tag");
    EXPECT_TRUE(cam.SendTo(server.local_port(), forked_ok));
    EXPECT_TRUE(!RecvOneSip(loop, cam, dummy_ack, 40));

    // Wrong From tag BYE from same peer must get 481 and NOT kill the dialog
    const std::string wrong_tag_bye =
        "BYE sip:" + kServerId + "@" + kPublicIp + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-devbye-bad\r\n"
        "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=wrong-tag\r\n"
        "To: " + std::string(inv2.GetHeader("from").value_or("")) + "\r\n"
        "Call-ID: call-dev-bye\r\n"
        "CSeq: 1 BYE\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(cam.SendTo(server.local_port(), wrong_tag_bye));
    gb28181::SipMessage bad_bye_resp;
    EXPECT_TRUE(RecvOneSip(loop, cam, bad_bye_resp));
    EXPECT_EQ(bad_bye_resp.status_code, 481);
    EXPECT_EQ(bye_count, 0);

    const std::string dev_bye =
        "BYE sip:" + kServerId + "@" + kPublicIp + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-devbye-1\r\n"
        "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=cam-bye-tag\r\n"
        "To: " + std::string(inv2.GetHeader("from").value_or("")) + "\r\n"
        "Call-ID: call-dev-bye\r\n"
        "CSeq: 1 BYE\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(cam.SendTo(server.local_port(), dev_bye));

    gb28181::SipMessage bye_resp;
    EXPECT_TRUE(RecvOneSip(loop, cam, bye_resp));
    EXPECT_EQ(bye_resp.status_code, 200);
    EXPECT_EQ(bye_count, 1);

    // Duplicate device BYE -> 481, does NOT re-fire OnDialogBye
    EXPECT_TRUE(cam.SendTo(server.local_port(), dev_bye));
    gb28181::SipMessage bye_resp2;
    EXPECT_TRUE(RecvOneSip(loop, cam, bye_resp2));
    EXPECT_EQ(bye_resp2.status_code, 481);
    EXPECT_EQ(bye_count, 1);

    // C) Device superseded by a new peer port -> OnDeviceSuperseded fires once, OnDeviceOffline stays 0
    UdpPeer cam_new;
    EXPECT_TRUE(RegisterDevice(loop, cam_new, server.local_port(), kDev1, 2));
    EXPECT_EQ(superseded_count, 1);
    EXPECT_EQ(offline_count, 0);

    server.Stop();
}

} // namespace

int main() {
    TestGbSdpAndSsrcA3();
    TestInviteDialogFlowSsrcOverrideAndPeerRouting();
    TestInviteTimerARetransmitBackoff();
    TestFailureDeviceByeAndSuperseded();

    if (g_failures == 0) {
        std::cout << "[PASS] test_sip_invite_dialog\n";
        return 0;
    }
    std::cerr << "[FAIL] test_sip_invite_dialog: " << g_failures << " failures\n";
    return 1;
}
