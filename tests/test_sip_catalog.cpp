#include "reactor/event_loop.h"
#include "sip/catalog.h"
#include "sip/sdp.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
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

constexpr const char* kServerId = "34020000002000000001";
constexpr const char* kRealm = "3402000000";
constexpr const char* kNvr1 = "34020000001110000001";
constexpr const char* kCh1 = "34020000001310000001";
constexpr const char* kCh2Off = "34020000001310000002";
constexpr const char* kCh3 = "34020000001310000003";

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
        if (fd_ >= 0) ::close(fd_);
    }

    int fd() const { return fd_; }
    uint16_t port() const { return port_; }

    bool SendTo(uint16_t dst_port, const std::string& data) const {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        dst.sin_port = ::htons(dst_port);
        return ::sendto(fd_, data.data(), data.size(), 0,
                        reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
               static_cast<ssize_t>(data.size());
    }

    bool TryRecv(std::string& out) const {
        char buf[65536];
        const ssize_t n = ::recvfrom(fd_, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n <= 0) return false;
        out.assign(buf, static_cast<size_t>(n));
        return true;
    }

private:
    int fd_{-1};
    uint16_t port_{0};
};

std::string MakeRegister(const std::string& dev_id, uint16_t src_port, int cseq) {
    return "REGISTER sip:" + std::string(kServerId) + "@" + kRealm + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";branch=z9hG4bK-reg-" + std::to_string(cseq) + "\r\n"
           "From: <sip:" + dev_id + "@" + kRealm + ">;tag=ft-" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + dev_id + "@" + kRealm + ">\r\n"
           "Call-ID: reg-" + dev_id + "\r\n"
           "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
           "Contact: <sip:" + dev_id + "@127.0.0.1:" + std::to_string(src_port) + ">\r\n"
           "Expires: 3600\r\n"
           "Content-Length: 0\r\n\r\n";
}

std::string MakeCatalogRespMessage(const std::string& dev_id,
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
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";branch=z9hG4bK-cat-" + std::to_string(cseq) + "\r\n"
           "From: <sip:" + dev_id + "@" + kRealm + ">;tag=cat-" + std::to_string(cseq) + "\r\n"
           "To: <sip:" + std::string(kServerId) + "@" + kRealm + ">\r\n"
           "Call-ID: cat-resp-" + std::to_string(cseq) + "\r\n"
           "CSeq: " + std::to_string(cseq) + " MESSAGE\r\n"
           "Content-Type: Application/MANSCDP+xml\r\n"
           "Content-Length: " + std::to_string(xml.size()) + "\r\n\r\n" + xml;
}

// 1. Auto Catalog query on REGISTER 200 OK + bounded retries on UDP drop + multi-packet commit + channel-level INVITE routing
void TestAutoCatalogRetryMultiPacketAndChannelInvite() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.public_ip = "127.0.0.1";
    cfg.realm = kRealm;
    cfg.server_id = kServerId;
    cfg.password = "";
    cfg.catalog_query_retry_ms = 40;
    cfg.catalog_query_max_retries = 2; // 1 initial + 2 retries = 3 total attempts
    cfg.timeout_check_interval_ms = 20;

    gb28181::SipDialog ok_dialog;
    bool got_invite_ok = false;
    gb28181::SipServer server(loop, cfg);
    server.SetOnInviteOk([&](const std::string&, const gb28181::SipDialog& d) {
        ok_dialog = d;
        got_invite_ok = true;
    });
    EXPECT_TRUE(server.Start());

    UdpPeer nvr;
    EXPECT_TRUE(nvr.SendTo(server.local_port(), MakeRegister(kNvr1, nvr.port(), 1)));

    // Drop the 1st Catalog query (simulate UDP loss); reply 200 OK + multi-packet Catalog on 2nd attempt!
    bool got_reg_200 = false;
    int catalog_queries = 0;
    std::string first_query_call_id;
    uint32_t query_sn = 0;
    int catalog_resp_200_count = 0;
    bool sent_frag2 = false;
    bool had_catalog_after_frag1 = true;

    auto poll = loop.RunEvery(10, [&]() {
        std::string raw;
        while (nvr.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m)) continue;
            if (!m.is_request && m.status_code == 200) {
                const auto cseq = m.GetHeader("cseq").value_or("");
                if (cseq.find("REGISTER") != std::string_view::npos) {
                    got_reg_200 = true;
                } else if (cseq.find("MESSAGE") != std::string_view::npos) {
                    ++catalog_resp_200_count;
                    if (catalog_resp_200_count == 1 && !sent_frag2) {
                        // After frag 1 (2/3), table must NOT be committed yet!
                        const auto dev = server.device_manager().FindDevice(kNvr1);
                        had_catalog_after_frag1 = (dev && dev->has_catalog);
                        // Send frag 2 (remaining 1/3)
                        nvr.SendTo(server.local_port(),
                                   MakeCatalogRespMessage(kNvr1, nvr.port(), 11, query_sn, 3,
                                                          {{kCh3, "Cam 3", "ON"}}));
                        sent_frag2 = true;
                    } else if (catalog_resp_200_count == 2) {
                        // Wait a bit longer to ensure NO further retries happen after answer!
                    }
                }
            } else if (m.is_request && m.method == "MESSAGE") {
                ++catalog_queries;
                const auto cid = std::string(m.GetHeader("call-id").value_or(""));
                const auto sn_str = gb28181::ExtractXmlTag(m.body, "SN");
                const auto cmd = gb28181::ExtractXmlTag(m.body, "CmdType");
                EXPECT_TRUE(cmd.has_value() && *cmd == "Catalog");
                if (catalog_queries == 1) {
                    first_query_call_id = cid;
                    if (sn_str) query_sn = static_cast<uint32_t>(std::stoul(*sn_str));
                    // Drop 1st query to test retry!
                } else if (catalog_queries == 2) {
                    EXPECT_EQ(cid, first_query_call_id);
                    // Ack query with 200 OK and send fragment 1 (2 of 3)
                    nvr.SendTo(server.local_port(), gb28181::BuildSipResponse(m, 200, "OK", {}, "", "nvr-tag"));
                    nvr.SendTo(server.local_port(),
                               MakeCatalogRespMessage(kNvr1, nvr.port(), 10, query_sn, 3,
                                                      {{kCh1, "Cam 1", "ON"}, {kCh2Off, "Cam 2", "OFF"}}));
                }
            }
        }
    });
    auto done_timer = loop.RunAfter(250, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(poll);
    loop.CancelTimer(done_timer);

    EXPECT_TRUE(got_reg_200);
    EXPECT_EQ(catalog_queries, 2); // 1 dropped + 1 retried, then stopped immediately on 200 OK!
    EXPECT_EQ(catalog_resp_200_count, 2);
    EXPECT_TRUE(!had_catalog_after_frag1);

    // Verify DeviceManager has all 3 channels committed atomically.
    const auto dev = server.device_manager().FindDevice(kNvr1);
    EXPECT_TRUE(dev.has_value() && dev->has_catalog && dev->channels.size() == 3u);

    // OFF channel must fail SendInvite without sending any UDP datagram.
    EXPECT_TRUE(!server.SendInvite(kCh2Off, 10000, 100000001u, "call-off"));
    std::string unexpected;
    EXPECT_TRUE(!nvr.TryRecv(unexpected));

    // ON channel kCh1 routes INVITE to parent kNvr1's UDP port with channel_id in Req-URI, To, Subject, SDP u=!
    EXPECT_TRUE(server.SendInvite(kCh1, 10002, 100000001u, "call-ch1"));

    bool got_invite = false;
    bool got_ack = false;
    bool got_bye = false;
    auto inv_poll = loop.RunEvery(10, [&]() {
        std::string raw;
        while (nvr.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m) || !m.is_request) continue;
            if (m.method == "INVITE" && !got_invite) {
                got_invite = true;
                EXPECT_TRUE(m.request_uri.find(std::string("sip:") + kCh1 + "@127.0.0.1:") == 0);
                EXPECT_TRUE(m.GetHeader("to").value_or("").find(kCh1) != std::string_view::npos);
                EXPECT_TRUE(m.GetHeader("subject").value_or("").find(std::string(kCh1) + ":0100000001") == 0);
                gb28181::GbSdpInfo sdp;
                EXPECT_TRUE(gb28181::ParseGbSdp(m.body, sdp));
                EXPECT_EQ(sdp.uri, std::string(kCh1) + ":0");
                EXPECT_EQ(sdp.port, 10002u);

                const std::string ok_sdp = gb28181::BuildGbInviteSdp(
                    kServerId, kCh1, "127.0.0.1", nvr.port(), 100000001u);
                nvr.SendTo(server.local_port(),
                           gb28181::BuildSipResponse(m, 200, "OK",
                                                     {{"Content-Type", "APPLICATION/SDP"}},
                                                     ok_sdp, "nvr-dlg-1"));
            } else if (m.method == "ACK") {
                got_ack = true;
                EXPECT_TRUE(m.GetHeader("to").value_or("").find(kCh1) != std::string_view::npos);
                EXPECT_TRUE(server.SendBye("call-ch1"));
            } else if (m.method == "BYE") {
                got_bye = true;
                EXPECT_TRUE(m.GetHeader("to").value_or("").find(kCh1) != std::string_view::npos);
                loop.Quit();
            }
        }
    });
    auto inv_guard = loop.RunAfter(800, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(inv_poll);
    loop.CancelTimer(inv_guard);

    EXPECT_TRUE(got_invite);
    EXPECT_TRUE(got_invite_ok);
    EXPECT_EQ(ok_dialog.device_id, kNvr1);
    EXPECT_EQ(ok_dialog.channel_id, kCh1);
    EXPECT_TRUE(got_ack);
    EXPECT_TRUE(got_bye);

    server.Stop();
}

// 2. Strict bounded retry cap (exact 1 + max_retries = 3 with refresh=0) + Spoofed/stale-peer Catalog rejected (403)
//    + timeout fallback commits partial fragment + catalog_refresh_ms periodic refresh
void TestSpoofStaleRejectRetryCapTimeoutFallbackAndRefresh() {
    // 2a. Strict upper bound test with catalog_refresh_ms = 0: unresponsive device gets EXACTLY 3 queries (1 + 2 retries).
    {
        gb28181::EventLoop loop;
        gb28181::SipServerConfig cfg;
        cfg.bind_ip = "127.0.0.1";
        cfg.bind_port = 0;
        cfg.public_ip = "127.0.0.1";
        cfg.realm = kRealm;
        cfg.server_id = kServerId;
        cfg.password = "";
        cfg.catalog_query_retry_ms = 25;
        cfg.catalog_query_max_retries = 2; // 1 initial + 2 retries = EXACTLY 3 total sends
        cfg.catalog_refresh_ms = 0;
        cfg.timeout_check_interval_ms = 20;

        gb28181::SipServer server(loop, cfg);
        EXPECT_TRUE(server.Start());

        UdpPeer silent_ipc;
        EXPECT_TRUE(silent_ipc.SendTo(server.local_port(), MakeRegister(kNvr1, silent_ipc.port(), 1)));
        int queries = 0;
        auto poll = loop.RunEvery(10, [&]() {
            std::string raw;
            while (silent_ipc.TryRecv(raw)) {
                gb28181::SipMessage m;
                if (gb28181::ParseSipMessage(raw, m) && m.is_request && m.method == "MESSAGE") {
                    ++queries;
                }
            }
        });
        // 180ms is >> 25ms * 2 (50ms), so an unbounded retry loop would send >= 7 queries!
        auto guard = loop.RunAfter(180, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(poll);
        loop.CancelTimer(guard);
        EXPECT_EQ(queries, 3);
        server.Stop();
    }

    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.public_ip = "127.0.0.1";
    cfg.realm = kRealm;
    cfg.server_id = kServerId;
    cfg.password = "";
    cfg.catalog_query_retry_ms = 25;
    cfg.catalog_query_max_retries = 2;
    cfg.catalog_assembly_timeout_ms = 90;
    cfg.catalog_refresh_ms = 140;
    cfg.timeout_check_interval_ms = 20;

    gb28181::SipServer server(loop, cfg);
    EXPECT_TRUE(server.Start());

    UdpPeer nvr_old;
    UdpPeer nvr_new;
    UdpPeer attacker;

    EXPECT_TRUE(nvr_old.SendTo(server.local_port(), MakeRegister(kNvr1, nvr_old.port(), 1)));
    {
        auto g1 = loop.RunAfter(60, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(g1);
        std::string drain;
        while (nvr_old.TryRecv(drain)) {}
    }

    // 2b. Attacker sends spoofed Catalog claiming kNvr1 -> MUST receive 403 Forbidden and NOT update channels!
    EXPECT_TRUE(attacker.SendTo(server.local_port(),
                                MakeCatalogRespMessage(kNvr1, attacker.port(), 1, 999, 1,
                                                       {{kCh1, "Spoof", "ON"}})));
    int attacker_status = 0;
    auto t2 = loop.RunEvery(10, [&]() {
        std::string raw;
        while (attacker.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (gb28181::ParseSipMessage(raw, m) && !m.is_request) {
                attacker_status = m.status_code;
                loop.Quit();
            }
        }
    });
    auto g2 = loop.RunAfter(300, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(t2);
    loop.CancelTimer(g2);
    EXPECT_EQ(attacker_status, 403);
    EXPECT_TRUE(!server.device_manager().ResolveChannel(kCh1).has_value());

    // 2c. nvr_new supersedes nvr_old; nvr_old's stale Catalog MUST be rejected with 403!
    EXPECT_TRUE(nvr_new.SendTo(server.local_port(), MakeRegister(kNvr1, nvr_new.port(), 2)));
    bool new_reg_ok = false;
    uint32_t new_sn1 = 0;
    uint32_t new_sn2 = 0;
    int stale_status = 0;
    bool sent_stale_and_partial = false;

    auto t3 = loop.RunEvery(10, [&]() {
        std::string raw;
        while (nvr_new.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m)) continue;
            if (!m.is_request && m.status_code == 200 &&
                m.GetHeader("cseq").value_or("").find("REGISTER") != std::string_view::npos) {
                new_reg_ok = true;
            } else if (m.is_request && m.method == "MESSAGE") {
                nvr_new.SendTo(server.local_port(), gb28181::BuildSipResponse(m, 200, "OK", {}, "", "nvr-new"));
                const auto sn_str = gb28181::ExtractXmlTag(m.body, "SN");
                const uint32_t sn = sn_str ? static_cast<uint32_t>(std::stoul(*sn_str)) : 0;
                if (new_sn1 == 0) {
                    new_sn1 = sn;
                } else if (sn != new_sn1 && new_sn2 == 0) {
                    new_sn2 = sn; // periodic catalog_refresh_ms fired with a fresh SN!
                }
            }
        }
        if (new_reg_ok && new_sn1 != 0 && !sent_stale_and_partial) {
            sent_stale_and_partial = true;
            // Stale nvr_old tries to inject Catalog -> expect 403
            nvr_old.SendTo(server.local_port(),
                           MakeCatalogRespMessage(kNvr1, nvr_old.port(), 50, new_sn1, 1,
                                                  {{kCh2Off, "Stale", "ON"}}));
            // Real nvr_new sends ONLY fragment 1 of SumNum=2 (simulate lost fragment 2) -> timeout fallback commits kCh1!
            nvr_new.SendTo(server.local_port(),
                           MakeCatalogRespMessage(kNvr1, nvr_new.port(), 51, new_sn1, 2,
                                                  {{kCh1, "Partial Cam 1", "ON"}}));
        }
        while (nvr_old.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (gb28181::ParseSipMessage(raw, m) && !m.is_request &&
                m.GetHeader("cseq").value_or("").find("MESSAGE") != std::string_view::npos) {
                stale_status = m.status_code;
            }
        }
        if (stale_status == 403 && new_sn2 != 0 && server.device_manager().ResolveChannel(kCh1).has_value()) {
            loop.Quit();
        }
    });
    auto g3 = loop.RunAfter(600, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(t3);
    loop.CancelTimer(g3);

    EXPECT_TRUE(new_reg_ok);
    EXPECT_EQ(stale_status, 403);
    EXPECT_TRUE(new_sn2 != 0 && new_sn2 != new_sn1); // periodic catalog_refresh_ms worked!
    const auto resolved_k1 = server.device_manager().ResolveChannel(kCh1);
    EXPECT_TRUE(resolved_k1.has_value() && resolved_k1->peer_port == nvr_new.port());
    EXPECT_TRUE(!server.device_manager().ResolveChannel(kCh2Off).has_value());

    server.Stop();
}

} // namespace

int main() {
    TestAutoCatalogRetryMultiPacketAndChannelInvite();
    TestSpoofStaleRejectRetryCapTimeoutFallbackAndRefresh();

    if (g_failures == 0) {
        std::printf("ALL test_sip_catalog PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_sip_catalog FAILED with %d failure(s)\n", g_failures);
    return 1;
}
