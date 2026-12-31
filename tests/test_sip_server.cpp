#include "reactor/event_loop.h"
#include "sip/sip_auth.h"
#include "sip/sip_message.h"
#include "sip/sip_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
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
const std::string kRealm = "3402000000";
const std::string kUri = "sip:34020000002000000001@3402000000";

class UdpClient {
public:
    UdpClient() {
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
    ~UdpClient() {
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

// Runs EventLoop until client receives one response or timeout_ms expires.
bool SendAndRecv(gb28181::EventLoop& loop,
                 const UdpClient& client,
                 uint16_t server_port,
                 const std::string& req,
                 gb28181::SipMessage& resp_out,
                 uint64_t timeout_ms = 500) {
    if (!client.SendTo(server_port, req)) {
        return false;
    }
    bool got = false;
    auto timer_id = loop.RunAfter(timeout_ms, [&]() { loop.Quit(); });
    loop.AddFd(client.fd(), EPOLLIN, [&](uint32_t) {
        std::string raw;
        while (client.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (!gb28181::ParseSipMessage(raw, m)) continue;
            // Politely ack server-initiated MESSAGE (Query Catalog) with 200 OK like a v1 IPC.
            if (m.is_request && m.method == "MESSAGE") {
                client.SendTo(server_port, gb28181::BuildSipResponse(m, 200, "OK", {}, "", "v1-cat"));
                continue;
            }
            resp_out = std::move(m);
            got = true;
            loop.Quit();
            break;
        }
    });
    loop.Run();
    loop.DelFd(client.fd());
    loop.CancelTimer(timer_id);
    return got;
}

std::string MakeRegisterReq(const std::string& device_id,
                            uint16_t src_port,
                            int cseq,
                            uint32_t expires,
                            const std::string& auth_hdr = "",
                            bool multi_via_compact = false) {
    std::string req = "REGISTER " + kUri + " SIP/2.0\r\n";
    if (multi_via_compact) {
        req += "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";rport;branch=z9hG4bK-p1-" + std::to_string(cseq) + "\r\n";
        req += "v: SIP/2.0/UDP 10.0.0.5:5060;branch=z9hG4bK-c2-" + std::to_string(cseq) + "\r\n";
        req += "f: <sip:" + device_id + "@" + kRealm + ">;tag=ft-" + std::to_string(cseq) + "\r\n";
        req += "t: <sip:" + device_id + "@" + kRealm + ">\r\n";
        req += "i: reg-call-" + device_id + "\r\n";
    } else {
        req += "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";rport;branch=z9hG4bK-" + std::to_string(cseq) + "\r\n";
        req += "From: <sip:" + device_id + "@" + kRealm + ">;tag=ft-" + std::to_string(cseq) + "\r\n";
        req += "To: <sip:" + device_id + "@" + kRealm + ">\r\n";
        req += "Call-ID: reg-call-" + device_id + "\r\n";
    }
    req += "CSeq: " + std::to_string(cseq) + " REGISTER\r\n";
    req += "Contact: <sip:" + device_id + "@127.0.0.1:" + std::to_string(src_port) + ">\r\n";
    req += "Expires: " + std::to_string(expires) + "\r\n";
    if (!auth_hdr.empty()) {
        req += "Authorization: " + auth_hdr + "\r\n";
    }
    req += "Content-Length: 0\r\n\r\n";
    return req;
}

std::string MakeMessageReq(const std::string& device_id,
                           uint16_t src_port,
                           int cseq,
                           const std::string& cmd_type) {
    const std::string xml =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Notify>\r\n"
        "<CmdType>" + cmd_type + "</CmdType>\r\n"
        "<SN>" + std::to_string(cseq) + "</SN>\r\n"
        "<DeviceID>" + device_id + "</DeviceID>\r\n"
        "<Status>OK</Status>\r\n"
        "</Notify>\r\n";
    return "MESSAGE " + kUri + " SIP/2.0\r\n"
           "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(src_port) + ";branch=z9hG4bK-m-" + std::to_string(cseq) + "\r\n"
           "From: <sip:" + device_id + "@" + kRealm + ">;tag=mt-" + std::to_string(cseq) + "\r\n"
           "To: <sip:34020000002000000001@" + kRealm + ">\r\n"
           "Call-ID: msg-call-" + std::to_string(cseq) + "\r\n"
           "CSeq: " + std::to_string(cseq) + " MESSAGE\r\n"
           "Content-Type: Application/MANSCDP+xml\r\n"
           "Content-Length: " + std::to_string(xml.size()) + "\r\n\r\n" + xml;
}

std::string ExtractNonceFromWwwAuth(std::string_view hdr) {
    const std::string key = "nonce=\"";
    const size_t p = hdr.find(key);
    if (p == std::string_view::npos) return "";
    const size_t start = p + key.size();
    const size_t end = hdr.find('"', start);
    if (end == std::string_view::npos) return "";
    return std::string(hdr.substr(start, end - start));
}

// 1. Full auth REGISTER (401 -> qop=auth -> 200 OK with multi-Via + Expires cap) + Keepalive + Catalog + Timeout
void TestRegisterKeepaliveCatalogAndTimeout() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.password = "12345678";
    cfg.keepalive_timeout_ms = 140;
    cfg.nonce_ttl_ms = 5000;
    cfg.timeout_check_interval_ms = 20;

    std::vector<std::string> offlines;
    gb28181::SipServer server(loop, cfg, [&](const std::string& id) {
        offlines.push_back(id);
        loop.Quit();
    });
    EXPECT_TRUE(server.Start());
    EXPECT_TRUE(server.local_port() > 0);
    if (server.local_port() == 0) return;

    UdpClient cam;
    gb28181::SipMessage resp;

    // Invalid DeviceID -> 400 Bad Request
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeRegisterReq("12345", cam.port(), 1, 3600), resp));
    EXPECT_EQ(resp.status_code, 400);

    // Step 1: Unauthenticated REGISTER (with multi-Via + compact headers + Expires=7200) -> 401
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeRegisterReq(kDev1, cam.port(), 2, 7200, "", true), resp));
    EXPECT_EQ(resp.status_code, 401);
    EXPECT_EQ(resp.GetHeaders("via").size(), static_cast<size_t>(2));
    auto www_auth = resp.GetHeader("www-authenticate");
    EXPECT_TRUE(www_auth.has_value());
    const std::string nonce = www_auth ? ExtractNonceFromWwwAuth(*www_auth) : "";
    EXPECT_EQ(nonce.size(), static_cast<size_t>(32));

    // Step 2: Wrong password -> 401 with fresh nonce
    const std::string bad_digest = gb28181::ComputeDigestResponse(
        kDev1, kRealm, "12345679", "REGISTER", kUri, nonce);
    const std::string bad_auth = "Digest username=\"" + kDev1 + "\", realm=\"" + kRealm +
                                 "\", nonce=\"" + nonce + "\", uri=\"" + kUri +
                                 "\", response=\"" + bad_digest + "\", algorithm=MD5";
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeRegisterReq(kDev1, cam.port(), 3, 7200, bad_auth), resp));
    EXPECT_EQ(resp.status_code, 401);
    const std::string nonce2 = resp.GetHeader("www-authenticate")
                                   ? ExtractNonceFromWwwAuth(*resp.GetHeader("www-authenticate"))
                                   : "";
    EXPECT_EQ(nonce2.size(), static_cast<size_t>(32));
    EXPECT_TRUE(nonce2 != nonce);

    // Step 3: Valid qop=auth REGISTER with username != DeviceID & multi-Via -> 200 OK with Expires: 3600
    const std::string good_digest = gb28181::ComputeDigestResponse(
        "cam_user", kRealm, "12345678", "REGISTER", kUri, nonce2, "auth", "00000001", "deadbeef");
    const std::string good_auth = "Digest username=\"cam_user\", realm=\"" + kRealm +
                                  "\", nonce=\"" + nonce2 + "\", uri=\"" + kUri +
                                  "\", qop=auth, nc=00000001, cnonce=\"deadbeef\", response=\"" +
                                  good_digest + "\", algorithm=MD5";
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeRegisterReq(kDev1, cam.port(), 4, 7200, good_auth, true), resp));
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_EQ(resp.GetHeaders("via").size(), static_cast<size_t>(2));
    auto exp_hdr = resp.GetHeader("expires");
    EXPECT_TRUE(exp_hdr.has_value() && *exp_hdr == "3600");
    EXPECT_EQ(server.device_manager().OnlineCount(), static_cast<size_t>(1));

    // Step 4: Replay same nonce2 -> 401
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeRegisterReq(kDev1, cam.port(), 5, 3600, good_auth), resp));
    EXPECT_EQ(resp.status_code, 401);

    // Step 5: Keepalive MESSAGE -> 200 OK
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeMessageReq(kDev1, cam.port(), 6, "Keepalive"), resp));
    EXPECT_EQ(resp.status_code, 200);

    // Step 6: Non-Keepalive MESSAGE (Catalog) -> 200 OK without breaking online state
    EXPECT_TRUE(SendAndRecv(loop, cam, server.local_port(),
                            MakeMessageReq(kDev1, cam.port(), 7, "Catalog"), resp));
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_EQ(server.device_manager().OnlineCount(), static_cast<size_t>(1));

    // Step 7: Wait for Keepalive timeout (~140ms) -> OnDeviceOffline fires automatically
    auto safety_timer = loop.RunAfter(1000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(safety_timer);
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
    if (!offlines.empty()) {
        EXPECT_EQ(offlines[0], kDev1);
    }
    EXPECT_EQ(server.device_manager().OnlineCount(), static_cast<size_t>(0));

    server.Stop();
}

// 2. Skip-auth mode + supersede old peer + old peer Keepalive 403 + Expires=0 deregister + malformed UDP + recv budget
void TestSkipAuthSupersedeDeregisterMalformedAndBudget() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.password = ""; // Skip auth mode
    cfg.keepalive_timeout_ms = 2000;
    cfg.timeout_check_interval_ms = 50;
    cfg.max_packets_per_tick = 4; // Exercise per-tick budget

    std::vector<std::string> offlines;
    gb28181::SipServer server(loop, cfg, [&](const std::string& id) { offlines.push_back(id); });
    EXPECT_TRUE(server.Start());
    if (server.local_port() == 0) return;

    UdpClient cam_old;
    UdpClient cam_new;
    gb28181::SipMessage resp;

    // Malformed UDP datagrams (garbage, missing Via, Content-Length mismatch) must NOT crash or register
    EXPECT_TRUE(cam_old.SendTo(server.local_port(), "GARBAGE_NOT_SIP"));
    EXPECT_TRUE(cam_old.SendTo(server.local_port(),
                               "REGISTER " + kUri + " SIP/2.0\r\n"
                               "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=1\r\n"
                               "To: <sip:" + kDev1 + "@" + kRealm + ">\r\n"
                               "Call-ID: bad1\r\nCSeq: 1 REGISTER\r\nContent-Length: 0\r\n\r\n"));
    EXPECT_TRUE(cam_old.SendTo(server.local_port(),
                               "MESSAGE " + kUri + " SIP/2.0\r\n"
                               "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bK-b\r\n"
                               "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=1\r\n"
                               "To: <sip:" + kDev1 + "@" + kRealm + ">\r\n"
                               "Call-ID: bad2\r\nCSeq: 1 MESSAGE\r\nContent-Length: 99\r\n\r\nabc"));

    // Valid skip-auth REGISTER from cam_old -> 200 OK
    EXPECT_TRUE(SendAndRecv(loop, cam_old, server.local_port(),
                            MakeRegisterReq(kDev1, cam_old.port(), 1, 600), resp));
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_TRUE(server.bad_packets() >= 3);
    EXPECT_EQ(server.device_manager().OnlineCount(), static_cast<size_t>(1));

    // Duplicate DeviceID REGISTER from cam_new supersedes cam_old
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(),
                            MakeRegisterReq(kDev1, cam_new.port(), 2, 600), resp));
    EXPECT_EQ(resp.status_code, 200);

    // cam_old Keepalive must be rejected with 403 and NOT renew lease
    EXPECT_TRUE(SendAndRecv(loop, cam_old, server.local_port(),
                            MakeMessageReq(kDev1, cam_old.port(), 3, "Keepalive"), resp));
    EXPECT_EQ(resp.status_code, 403);

    // cam_new Keepalive succeeds with 200 OK
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(),
                            MakeMessageReq(kDev1, cam_new.port(), 4, "Keepalive"), resp));
    EXPECT_EQ(resp.status_code, 200);

    // Burst 10 Catalog MESSAGEs (> max_packets_per_tick=4): all 10 must get 200 OK across ticks
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(cam_new.SendTo(server.local_port(),
                                   MakeMessageReq(kDev1, cam_new.port(), 100 + i, "Catalog")));
    }
    int received = 0;
    auto burst_timer = loop.RunAfter(1000, [&]() { loop.Quit(); });
    loop.AddFd(cam_new.fd(), EPOLLIN, [&](uint32_t) {
        std::string raw;
        while (cam_new.TryRecv(raw)) {
            gb28181::SipMessage m;
            if (gb28181::ParseSipMessage(raw, m) && m.status_code == 200) {
                ++received;
            }
        }
        if (received >= 10) {
            loop.Quit();
        }
    });
    loop.Run();
    loop.DelFd(cam_new.fd());
    loop.CancelTimer(burst_timer);
    EXPECT_EQ(received, 10);

    // Expires=0 deregistration -> 200 OK with Expires: 0, Contact omitted, immediately offline + callback fired
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(),
                            MakeRegisterReq(kDev1, cam_new.port(), 200, 0), resp));
    EXPECT_EQ(resp.status_code, 200);
    auto exp0 = resp.GetHeader("expires");
    EXPECT_TRUE(exp0.has_value() && *exp0 == "0");
    EXPECT_TRUE(!resp.GetHeader("contact").has_value());
    EXPECT_EQ(server.device_manager().OnlineCount(), static_cast<size_t>(0));
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
    if (!offlines.empty()) {
        EXPECT_EQ(offlines[0], kDev1);
    }

    // Contact ;expires=7200 must be clamped to 3600 AND echoed Contact must NOT carry expires=7200
    const std::string contact_exp_reg =
        "REGISTER " + kUri + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam_new.port()) + ";branch=z9hG4bK-ce\r\n"
        "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=ft-ce\r\n"
        "To: <sip:" + kDev1 + "@" + kRealm + ">\r\n"
        "Call-ID: reg-ce-1\r\n"
        "CSeq: 201 REGISTER\r\n"
        "Contact: <sip:" + kDev1 + "@127.0.0.1:" + std::to_string(cam_new.port()) + ">;expires=7200\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(), contact_exp_reg, resp));
    EXPECT_EQ(resp.status_code, 200);
    auto ce_exp = resp.GetHeader("expires");
    EXPECT_TRUE(ce_exp.has_value() && *ce_exp == "3600");
    auto ce_contact = resp.GetHeader("contact");
    EXPECT_TRUE(ce_contact.has_value() && ce_contact->find("7200") == std::string_view::npos);

    // Malformed Expires: abc -> 400; invalid Keepalive DeviceID -> 400; unsupported OPTIONS -> 405 + Allow
    const std::string bad_exp_reg =
        "REGISTER " + kUri + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam_new.port()) + ";branch=z9hG4bK-be\r\n"
        "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=ft-be\r\n"
        "To: <sip:" + kDev1 + "@" + kRealm + ">\r\n"
        "Call-ID: reg-be-1\r\n"
        "CSeq: 202 REGISTER\r\n"
        "Expires: abc\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(), bad_exp_reg, resp));
    EXPECT_EQ(resp.status_code, 400);

    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(),
                            MakeMessageReq("bad_id", cam_new.port(), 203, "Keepalive"), resp));
    EXPECT_EQ(resp.status_code, 400);

    const std::string options_req =
        "OPTIONS " + kUri + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam_new.port()) + ";branch=z9hG4bK-opt\r\n"
        "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=ft-opt\r\n"
        "To: <sip:34020000002000000001@" + kRealm + ">\r\n"
        "Call-ID: opt-1\r\n"
        "CSeq: 204 OPTIONS\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_TRUE(SendAndRecv(loop, cam_new, server.local_port(), options_req, resp));
    EXPECT_EQ(resp.status_code, 405);
    EXPECT_TRUE(resp.GetHeader("allow").has_value());

    server.Stop();
}

// 3. ASan UAF safety: destroying SipServer inside OnDeviceOffline during REGISTER Expires=0
void TestSipServerSelfDestructionOnDeregister() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig cfg;
    cfg.bind_ip = "127.0.0.1";
    cfg.bind_port = 0;
    cfg.realm = kRealm;
    cfg.password = "";

    std::unique_ptr<gb28181::SipServer> server;
    bool offline_fired = false;
    server = std::make_unique<gb28181::SipServer>(loop, cfg, [&](const std::string&) {
        offline_fired = true;
        server.reset();
        loop.Quit();
    });
    EXPECT_TRUE(server->Start());
    const uint16_t port = server->local_port();
    if (port == 0) return;

    UdpClient cam;
    gb28181::SipMessage resp;
    EXPECT_TRUE(SendAndRecv(loop, cam, port, MakeRegisterReq(kDev1, cam.port(), 1, 600), resp));
    EXPECT_EQ(resp.status_code, 200);

    // Trigger Expires=0 deregistration which destroys server inside callback
    EXPECT_TRUE(cam.SendTo(port, MakeRegisterReq(kDev1, cam.port(), 2, 0)));
    auto guard = loop.RunAfter(500, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(guard);
    EXPECT_TRUE(offline_fired);
    EXPECT_TRUE(server == nullptr);
}

} // namespace

int main() {
    TestRegisterKeepaliveCatalogAndTimeout();
    TestSkipAuthSupersedeDeregisterMalformedAndBudget();
    TestSipServerSelfDestructionOnDeregister();

    if (g_failures == 0) {
        std::cout << "[PASS] test_sip_server\n";
        return 0;
    }
    std::cerr << "[FAIL] test_sip_server: " << g_failures << " failures\n";
    return 1;
}
