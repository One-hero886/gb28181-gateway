#include "media/stream_manager.h"
#include "ps_test_helpers.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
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
const std::string kDev2 = "34020000001320000002";
const std::string kServerId = "34020000002000000001";
const std::string kRealm = "3402000000";

struct FakeSink : public gb28181::MediaSink {
    int ready_count{0};
    int seq_count{0};
    int error_count{0};
    int last_error_status{0};
    std::vector<gb28181::MediaFramePtr> frames;
    std::function<void()> on_ready_cb;
    std::function<void(int)> on_error_cb;

    void OnStreamReady() override {
        ++ready_count;
        if (on_ready_cb) on_ready_cb();
    }
    void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {
        ++seq_count;
    }
    void OnVideoFrame(const gb28181::MediaFramePtr& frame) override {
        frames.push_back(frame);
    }
    void OnStreamError(int http_status, const char*) override {
        ++error_count;
        last_error_status = http_status;
        if (on_error_cb) on_error_cb(http_status);
    }
};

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

    bool SendTo(uint16_t dst_port, const void* data, size_t len) const {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        dst.sin_port = ::htons(dst_port);
        const ssize_t n = ::sendto(fd_, data, len, 0,
                                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        return n == static_cast<ssize_t>(len);
    }

    bool SendStr(uint16_t dst_port, const std::string& s) const {
        return SendTo(dst_port, s.data(), s.size());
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

std::vector<uint8_t> BuildRtpPacket(uint16_t seq, uint32_t ts, uint32_t ssrc, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80; // V=2
    pkt[1] = 0x60; // PT=96
    pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
    pkt[3] = static_cast<uint8_t>(seq & 0xFF);
    pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
    pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
    pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
    pkt[7] = static_cast<uint8_t>(ts & 0xFF);
    pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    pkt[11] = static_cast<uint8_t>(ssrc & 0xFF);
    std::copy(payload.begin(), payload.end(), pkt.begin() + 12);
    return pkt;
}

std::vector<uint8_t> BuildPsFrameBytes(bool keyframe, int64_t pts_90k) {
    std::vector<uint8_t> ps;
    if (keyframe) {
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader());
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1SystemHeader());
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1Psm());
        const std::vector<uint8_t> h264 = {
            0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
            0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80, 0xCC, 0xB2,
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x01
        };
        gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts_90k, std::nullopt, h264));
    } else {
        gb28181_test::AppendBytes(ps, gb28181_test::SpecC1PackHeader());
        // first_mb_in_slice=0 -> 0x9A starts with bit '1' (ue(0)=0)
        const std::vector<uint8_t> h264 = {
            0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x33
        };
        gb28181_test::AppendBytes(ps, gb28181_test::BuildPes(0xE0, pts_90k, std::nullopt, h264));
    }
    return ps;
}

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
    return got && gb28181::ParseSipMessage(raw, out);
}

bool RegisterCam(gb28181::EventLoop& loop,
                 const UdpPeer& cam,
                 uint16_t sip_port,
                 const std::string& dev_id,
                 int cseq,
                 uint32_t expires = 3600) {
    const std::string req =
        "REGISTER sip:" + kServerId + "@" + kRealm + " SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-r-" + std::to_string(cseq) + "\r\n"
        "From: <sip:" + dev_id + "@" + kRealm + ">;tag=ft-" + std::to_string(cseq) + "\r\n"
        "To: <sip:" + dev_id + "@" + kRealm + ">\r\n"
        "Call-ID: reg-" + dev_id + "\r\n"
        "CSeq: " + std::to_string(cseq) + " REGISTER\r\n"
        "Contact: <sip:" + dev_id + "@192.168.10.50:5060>\r\n"
        "Expires: " + std::to_string(expires) + "\r\n"
        "Content-Length: 0\r\n\r\n";
    if (!cam.SendStr(sip_port, req)) return false;
    gb28181::SipMessage resp;
    if (!RecvOneSip(loop, cam, resp) || resp.status_code != 200) return false;
    if (expires > 0) {
        // Ack server's automatic MESSAGE (Query Catalog) so v1 stream tests start with a clean UDP socket.
        gb28181::SipMessage cat;
        if (RecvOneSip(loop, cam, cat, 100) && cat.is_request && cat.method == "MESSAGE") {
            cam.SendStr(sip_port, gb28181::BuildSipResponse(cat, 200, "OK", {}, "", "v1-cat"));
        }
    }
    return true;
}

std::string Make200OkWithSdp(const gb28181::SipMessage& inv,
                             const std::string& dev_id,
                             uint32_t ssrc,
                             const std::string& to_tag) {
    const std::string sdp =
        "v=0\r\n"
        "o=" + dev_id + " 0 0 IN IP4 192.168.10.50\r\n"
        "s=Play\r\n"
        "c=IN IP4 192.168.10.50\r\n"
        "t=0 0\r\n"
        "m=video 30000 RTP/AVP 96\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 PS/90000\r\n"
        "y=" + gb28181::FormatGbSsrc(ssrc) + "\r\n";
    return gb28181::BuildSipResponse(
        inv, 200, "OK",
        {{"Contact", "<sip:" + dev_id + "@192.168.10.50:5060>"},
         {"Content-Type", "APPLICATION/SDP"}},
        sdp, to_tag);
}

void RunForMs(gb28181::EventLoop& loop, uint64_t ms) {
    auto t = loop.RunAfter(ms, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(t);
}

// Test 1: Offline 404, cold-start coalescing, 200 OK SSRC override -> RTP filter update,
//         mid-stream 1-GOP instant playback, IdleWait reuse & expiry BYE + 100% port recovery.
void TestColdStartCoalesceSsrcOverrideAndIdleWait() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";
    sip_cfg.invite_t1_ms = 200;

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::PortPool pool(18000, 18020);
    const size_t initial_free = pool.FreeCount();

    gb28181::StreamManagerConfig mgr_cfg;
    mgr_cfg.invite_timeout_ms = 500;
    mgr_cfg.upstream_timeout_ms = 2000;
    mgr_cfg.idle_timeout_ms = 140;
    gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

    // 1. Offline device -> immediate 404, no port consumed
    FakeSink offline_sink;
    EXPECT_TRUE(!mgr.Subscribe(kDev1, &offline_sink));
    EXPECT_EQ(offline_sink.error_count, 1);
    EXPECT_EQ(offline_sink.last_error_status, 404);
    EXPECT_EQ(pool.FreeCount(), initial_free);
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));

    // 2. Register camera and subscribe TWO cold-start viewers -> coalesced into ONE INVITE + ONE port
    UdpPeer cam;
    EXPECT_TRUE(RegisterCam(loop, cam, sip.local_port(), kDev1, 1));

    FakeSink sink1, sink2;
    EXPECT_TRUE(mgr.Subscribe(kDev1, &sink1));
    EXPECT_TRUE(mgr.Subscribe(kDev1, &sink2));
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(1));
    EXPECT_EQ(pool.FreeCount(), initial_free - 1);

    gb28181::SipMessage inv;
    EXPECT_TRUE(RecvOneSip(loop, cam, inv));
    EXPECT_EQ(inv.method, std::string("INVITE"));
    std::string extra_inv;
    EXPECT_TRUE(!cam.TryRecv(extra_inv)); // Only 1 INVITE sent!

    gb28181::GbSdpInfo inv_sdp;
    EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, inv_sdp));
    const uint16_t rtp_port = inv_sdp.port;
    const uint32_t requested_ssrc = inv_sdp.ssrc;
    EXPECT_TRUE(rtp_port >= 18000 && rtp_port <= 18020 && (rtp_port % 2 == 0));

    // 3. Camera replies 200 OK with OVERRIDDEN SSRC (0100008888 != requested_ssrc)
    const uint32_t device_ssrc = 100008888u;
    EXPECT_TRUE(device_ssrc != requested_ssrc);
    EXPECT_TRUE(cam.SendStr(sip.local_port(), Make200OkWithSdp(inv, kDev1, device_ssrc, "cam-t1")));

    gb28181::SipMessage ack;
    EXPECT_TRUE(RecvOneSip(loop, cam, ack));
    EXPECT_EQ(ack.method, std::string("ACK"));

    // 4. Send RTP with OLD requested_ssrc -> MUST be dropped by updated SSRC filter!
    const auto ps_idr = BuildPsFrameBytes(true, 9000);
    const auto ps_p1 = BuildPsFrameBytes(false, 12600);
    const auto ps_p2 = BuildPsFrameBytes(false, 16200);
    const auto bad_rtp1 = BuildRtpPacket(1, 9000, requested_ssrc, ps_idr);
    const auto bad_rtp2 = BuildRtpPacket(2, 12600, requested_ssrc, ps_p1);
    EXPECT_TRUE(cam.SendTo(rtp_port, bad_rtp1.data(), bad_rtp1.size()));
    EXPECT_TRUE(cam.SendTo(rtp_port, bad_rtp2.data(), bad_rtp2.size()));
    RunForMs(loop, 40);
    EXPECT_EQ(sink1.ready_count, 0);
    EXPECT_EQ(sink2.ready_count, 0);

    // 5. Send RTP with device_ssrc -> BOTH cold-start sinks become ready & receive IDR + P1!
    const auto rtp1 = BuildRtpPacket(10, 9000, device_ssrc, ps_idr);
    const auto rtp2 = BuildRtpPacket(11, 12600, device_ssrc, ps_p1);
    const auto rtp3 = BuildRtpPacket(12, 16200, device_ssrc, ps_p2);
    EXPECT_TRUE(cam.SendTo(rtp_port, rtp1.data(), rtp1.size()));
    EXPECT_TRUE(cam.SendTo(rtp_port, rtp2.data(), rtp2.size()));
    EXPECT_TRUE(cam.SendTo(rtp_port, rtp3.data(), rtp3.size()));
    RunForMs(loop, 50);

    EXPECT_EQ(sink1.ready_count, 1);
    EXPECT_EQ(sink2.ready_count, 1);
    EXPECT_EQ(sink1.seq_count, 1);
    EXPECT_EQ(sink2.seq_count, 1);
    EXPECT_TRUE(sink1.frames.size() >= 2);
    EXPECT_EQ(sink1.frames.size(), sink2.frames.size());

    // 6. Mid-stream 3rd sink subscribes -> immediately receives SPS/PPS + cached GOP
    FakeSink sink3;
    EXPECT_TRUE(mgr.Subscribe(kDev1, &sink3));
    EXPECT_EQ(sink3.ready_count, 1);
    EXPECT_EQ(sink3.seq_count, 1);
    EXPECT_EQ(sink3.frames.size(), sink1.frames.size());

    // 7. All 3 sinks unsubscribe -> enters IdleWait; sink4 joins before 140ms -> reuses stream without INVITE
    mgr.Unsubscribe(kDev1, &sink1);
    mgr.Unsubscribe(kDev1, &sink2);
    mgr.Unsubscribe(kDev1, &sink3);
    auto st_idle = mgr.FindStreamStats(kDev1);
    EXPECT_TRUE(st_idle.has_value() && st_idle->state == "IdleWait");

    RunForMs(loop, 50);
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(1));

    FakeSink sink4;
    EXPECT_TRUE(mgr.Subscribe(kDev1, &sink4));
    EXPECT_EQ(sink4.ready_count, 1);
    EXPECT_TRUE(sink4.frames.size() >= 2);
    auto st_stream = mgr.FindStreamStats(kDev1);
    EXPECT_TRUE(st_stream.has_value() && st_stream->state == "Streaming");
    std::string no_reinvite;
    EXPECT_TRUE(!cam.TryRecv(no_reinvite));

    // Wait > 140ms while sink4 is attached -> IdleWait timer was cancelled, stream stays alive
    RunForMs(loop, 180);
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(1));

    // 8. sink4 unsubscribes -> IdleWait expires after 140ms -> BYE sent to cam, port pool 100% restored
    mgr.Unsubscribe(kDev1, &sink4);
    gb28181::SipMessage bye;
    EXPECT_TRUE(RecvOneSip(loop, cam, bye, 400));
    EXPECT_EQ(bye.method, std::string("BYE"));
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
    EXPECT_EQ(pool.FreeCount(), initial_free);

    sip.Stop();
}

// Test 2: Edge Case 2 — Cold-start 504 timeout + 486 rejection + 200 OK ACK/media timeout + Device-initiated BYE
//         All reclaim port & session strictly ONCE.
void TestFaultBranchesSingleReclaim() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";
    sip_cfg.invite_t1_ms = 60;

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::PortPool pool(18100, 18110);
    const size_t initial_free = pool.FreeCount();

    gb28181::StreamManagerConfig mgr_cfg;
    mgr_cfg.invite_timeout_ms = 130;
    mgr_cfg.upstream_timeout_ms = 1000;
    mgr_cfg.idle_timeout_ms = 500;
    gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

    UdpPeer cam;
    EXPECT_TRUE(RegisterCam(loop, cam, sip.local_port(), kDev1, 1));

    // (A) Silent camera -> invite_timeout_ms (130ms) -> 504 once + port restored
    {
        FakeSink sink;
        EXPECT_TRUE(mgr.Subscribe(kDev1, &sink));
        EXPECT_EQ(pool.FreeCount(), initial_free - 1);
        RunForMs(loop, 200);
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(sink.last_error_status, 504);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
        std::string drain;
        while (cam.TryRecv(drain)) {}
    }

    // (B) Device rejects with 486 (sent twice) -> error once + port restored once
    {
        FakeSink sink;
        EXPECT_TRUE(mgr.Subscribe(kDev1, &sink));
        gb28181::SipMessage inv;
        EXPECT_TRUE(RecvOneSip(loop, cam, inv));
        const std::string r486 = gb28181::BuildSipResponse(inv, 486, "Busy Here", {}, "", "busy-1");
        EXPECT_TRUE(cam.SendStr(sip.local_port(), r486));
        EXPECT_TRUE(cam.SendStr(sip.local_port(), r486));
        RunForMs(loop, 60);
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
        std::string drain;
        while (cam.TryRecv(drain)) {}
    }

    // (C) Device replies 200 OK (and retransmits 200 OK as if ACK lost, never pushes RTP) ->
    //     invite_timeout_ms fires -> sends BYE, 504 once, port restored once
    {
        FakeSink sink;
        EXPECT_TRUE(mgr.Subscribe(kDev1, &sink));
        gb28181::SipMessage inv;
        EXPECT_TRUE(RecvOneSip(loop, cam, inv));
        const std::string ok = Make200OkWithSdp(inv, kDev1, 100000001u, "lost-ack-tag");
        EXPECT_TRUE(cam.SendStr(sip.local_port(), ok));
        gb28181::SipMessage ack1;
        EXPECT_TRUE(RecvOneSip(loop, cam, ack1));
        EXPECT_EQ(ack1.method, std::string("ACK"));
        // Retransmit 200 OK simulating lost ACK
        EXPECT_TRUE(cam.SendStr(sip.local_port(), ok));
        gb28181::SipMessage ack2;
        EXPECT_TRUE(RecvOneSip(loop, cam, ack2));
        EXPECT_EQ(ack2.method, std::string("ACK"));

        // Wait for invite_timeout_ms -> BYE sent, 504 once, port restored
        gb28181::SipMessage bye;
        EXPECT_TRUE(RecvOneSip(loop, cam, bye, 300));
        EXPECT_EQ(bye.method, std::string("BYE"));
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(sink.last_error_status, 504);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
    }

    // (D) Active stream torn down by device-initiated BYE -> 200 OK, error once, port restored once
    {
        FakeSink sink;
        EXPECT_TRUE(mgr.Subscribe(kDev1, &sink));
        gb28181::SipMessage inv;
        EXPECT_TRUE(RecvOneSip(loop, cam, inv));
        gb28181::GbSdpInfo sdp;
        EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, sdp));
        EXPECT_TRUE(cam.SendStr(sip.local_port(), Make200OkWithSdp(inv, kDev1, sdp.ssrc, "dev-bye-t")));
        gb28181::SipMessage ack;
        EXPECT_TRUE(RecvOneSip(loop, cam, ack));

        // Push IDR + P1 so stream enters Streaming
        const auto r1 = BuildRtpPacket(1, 9000, sdp.ssrc, BuildPsFrameBytes(true, 9000));
        const auto r2 = BuildRtpPacket(2, 12600, sdp.ssrc, BuildPsFrameBytes(false, 12600));
        EXPECT_TRUE(cam.SendTo(sdp.port, r1.data(), r1.size()));
        EXPECT_TRUE(cam.SendTo(sdp.port, r2.data(), r2.size()));
        RunForMs(loop, 40);
        EXPECT_EQ(sink.ready_count, 1);

        // Device sends BYE
        const std::string dev_bye =
            "BYE sip:" + kServerId + "@127.0.0.1 SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-dbye\r\n"
            "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=dev-bye-t\r\n"
            "To: " + std::string(inv.GetHeader("from").value_or("")) + "\r\n"
            "Call-ID: " + std::string(inv.GetHeader("call-id").value_or("")) + "\r\n"
            "CSeq: 1 BYE\r\n"
            "Content-Length: 0\r\n\r\n";
        EXPECT_TRUE(cam.SendStr(sip.local_port(), dev_bye));
        gb28181::SipMessage bye_ok;
        EXPECT_TRUE(RecvOneSip(loop, cam, bye_ok));
        EXPECT_EQ(bye_ok.status_code, 200);
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
    }

    sip.Stop();
}

// Test 3: Parallel 2-stream isolation under 10s (150ms) upstream RTP silence
void TestParallelStreamIsolationOnUpstreamSilence() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::PortPool pool(18200, 18210);
    const size_t initial_free = pool.FreeCount();

    gb28181::StreamManagerConfig mgr_cfg;
    mgr_cfg.invite_timeout_ms = 500;
    mgr_cfg.upstream_timeout_ms = 150;
    mgr_cfg.idle_timeout_ms = 500;
    gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

    UdpPeer camA, camB;
    EXPECT_TRUE(RegisterCam(loop, camA, sip.local_port(), kDev1, 1));
    EXPECT_TRUE(RegisterCam(loop, camB, sip.local_port(), kDev2, 1));

    FakeSink sinkA, sinkB;
    EXPECT_TRUE(mgr.Subscribe(kDev1, &sinkA));
    EXPECT_TRUE(mgr.Subscribe(kDev2, &sinkB));
    EXPECT_EQ(pool.FreeCount(), initial_free - 2);

    gb28181::SipMessage invA, invB;
    EXPECT_TRUE(RecvOneSip(loop, camA, invA));
    EXPECT_TRUE(RecvOneSip(loop, camB, invB));
    gb28181::GbSdpInfo sdpA, sdpB;
    EXPECT_TRUE(gb28181::ParseGbSdp(invA.body, sdpA));
    EXPECT_TRUE(gb28181::ParseGbSdp(invB.body, sdpB));
    EXPECT_TRUE(sdpA.port != sdpB.port);

    EXPECT_TRUE(camA.SendStr(sip.local_port(), Make200OkWithSdp(invA, kDev1, sdpA.ssrc, "tA")));
    EXPECT_TRUE(camB.SendStr(sip.local_port(), Make200OkWithSdp(invB, kDev2, sdpB.ssrc, "tB")));
    gb28181::SipMessage ackA, ackB;
    EXPECT_TRUE(RecvOneSip(loop, camA, ackA));
    EXPECT_TRUE(RecvOneSip(loop, camB, ackB));

    // Start both streams with IDR + P1
    auto sendFrame = [](const UdpPeer& c, const gb28181::GbSdpInfo& s, uint16_t seq, int64_t pts, bool idr) {
        const auto pkt = BuildRtpPacket(seq, static_cast<uint32_t>(pts), s.ssrc, BuildPsFrameBytes(idr, pts));
        c.SendTo(s.port, pkt.data(), pkt.size());
    };
    sendFrame(camA, sdpA, 1, 9000, true);
    sendFrame(camA, sdpA, 2, 12600, false);
    sendFrame(camB, sdpB, 1, 9000, true);
    sendFrame(camB, sdpB, 2, 12600, false);
    RunForMs(loop, 40);
    EXPECT_EQ(sinkA.ready_count, 1);
    EXPECT_EQ(sinkB.ready_count, 1);

    // Silence camA completely, while camB keeps pushing frames every 30ms for 220ms
    uint16_t seqB = 3;
    int64_t ptsB = 16200;
    auto pushB = loop.RunEvery(30, [&]() {
        sendFrame(camB, sdpB, seqB++, ptsB, false);
        ptsB += 3600;
    });
    RunForMs(loop, 230);
    loop.CancelTimer(pushB);

    // camA must be destroyed & sent BYE; camB must be completely unaffected!
    EXPECT_EQ(sinkA.error_count, 1);
    EXPECT_EQ(sinkB.error_count, 0);
    EXPECT_TRUE(sinkB.frames.size() >= 5);
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(1));
    EXPECT_EQ(pool.FreeCount(), initial_free - 1);

    gb28181::SipMessage byeA;
    std::string rawA;
    EXPECT_TRUE(camA.TryRecv(rawA) && gb28181::ParseSipMessage(rawA, byeA) && byeA.method == "BYE");

    const auto streams = mgr.ListStreams();
    EXPECT_EQ(streams.size(), static_cast<size_t>(1));
    if (streams.size() == 1) {
        EXPECT_EQ(streams[0].device_id, kDev2);
        EXPECT_EQ(streams[0].rtp_port, sdpB.port);
        EXPECT_EQ(streams[0].sinks, static_cast<size_t>(1));
    }

    // Tear down camB cleanly via idle timeout
    mgr.Unsubscribe(kDev2, &sinkB);
    RunForMs(loop, 600);
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
    EXPECT_EQ(pool.FreeCount(), initial_free);

    sip.Stop();
}

// Test 4: Edge Case 5 — Active stream destroyed immediately on Keepalive timeout, Expires=0, or Peer Supersede
void TestDeviceOfflineAndSupersededTeardown() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";
    sip_cfg.keepalive_timeout_ms = 140;
    sip_cfg.timeout_check_interval_ms = 20;

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::PortPool pool(18300, 18310);
    const size_t initial_free = pool.FreeCount();

    gb28181::StreamManagerConfig mgr_cfg;
    mgr_cfg.invite_timeout_ms = 1000;
    mgr_cfg.upstream_timeout_ms = 2000;
    mgr_cfg.idle_timeout_ms = 1000;
    gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

    auto startStreaming = [&](const UdpPeer& cam, FakeSink& sink, int reg_cseq) -> bool {
        if (!RegisterCam(loop, cam, sip.local_port(), kDev1, reg_cseq)) return false;
        if (!mgr.Subscribe(kDev1, &sink)) return false;
        gb28181::SipMessage inv;
        if (!RecvOneSip(loop, cam, inv)) return false;
        gb28181::GbSdpInfo sdp;
        if (!gb28181::ParseGbSdp(inv.body, sdp)) return false;
        if (!cam.SendStr(sip.local_port(), Make200OkWithSdp(inv, kDev1, sdp.ssrc, "live-t"))) return false;
        gb28181::SipMessage ack;
        if (!RecvOneSip(loop, cam, ack)) return false;
        const auto r1 = BuildRtpPacket(1, 9000, sdp.ssrc, BuildPsFrameBytes(true, 9000));
        const auto r2 = BuildRtpPacket(2, 12600, sdp.ssrc, BuildPsFrameBytes(false, 12600));
        cam.SendTo(sdp.port, r1.data(), r1.size());
        cam.SendTo(sdp.port, r2.data(), r2.size());
        RunForMs(loop, 35);
        return sink.ready_count == 1;
    };

    // (A) Keepalive timeout while streaming -> immediate teardown + sink error + port 100% restored
    {
        UdpPeer cam;
        FakeSink sink;
        EXPECT_TRUE(startStreaming(cam, sink, 1));
        EXPECT_EQ(pool.FreeCount(), initial_free - 1);
        RunForMs(loop, 200);
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
    }

    // (B) REGISTER Expires=0 while streaming -> immediate teardown + BYE + 200 OK + sink error + port 100% restored
    {
        UdpPeer cam;
        FakeSink sink;
        EXPECT_TRUE(startStreaming(cam, sink, 10));
        EXPECT_EQ(pool.FreeCount(), initial_free - 1);
        const std::string unreg_req =
            "REGISTER sip:" + kServerId + "@" + kRealm + " SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(cam.port()) + ";branch=z9hG4bK-r-11\r\n"
            "From: <sip:" + kDev1 + "@" + kRealm + ">;tag=ft-11\r\n"
            "To: <sip:" + kDev1 + "@" + kRealm + ">\r\n"
            "Call-ID: reg-" + kDev1 + "\r\n"
            "CSeq: 11 REGISTER\r\n"
            "Contact: <sip:" + kDev1 + "@192.168.10.50:5060>\r\n"
            "Expires: 0\r\n"
            "Content-Length: 0\r\n\r\n";
        EXPECT_TRUE(cam.SendStr(sip.local_port(), unreg_req));
        bool got_200 = false;
        bool got_bye = false;
        auto guard = loop.RunAfter(300, [&]() { loop.Quit(); });
        loop.AddFd(cam.fd(), EPOLLIN, [&](uint32_t) {
            std::string raw;
            while (cam.TryRecv(raw)) {
                gb28181::SipMessage m;
                if (!gb28181::ParseSipMessage(raw, m)) continue;
                if (!m.is_request && m.status_code == 200) got_200 = true;
                if (m.is_request && m.method == "BYE") got_bye = true;
            }
            if (got_200 && got_bye) loop.Quit();
        });
        loop.Run();
        loop.DelFd(cam.fd());
        loop.CancelTimer(guard);
        EXPECT_TRUE(got_200);
        EXPECT_TRUE(got_bye);
        EXPECT_EQ(sink.error_count, 1);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);
    }

    // (C) Same DeviceID superseded by new peer address while streaming -> immediate teardown + BYE to old peer + port 100% restored
    {
        UdpPeer cam_old, cam_new;
        FakeSink sink1, sink2;
        EXPECT_TRUE(startStreaming(cam_old, sink1, 20));
        EXPECT_TRUE(mgr.Subscribe(kDev1, &sink2));
        EXPECT_EQ(pool.FreeCount(), initial_free - 1);

        EXPECT_TRUE(RegisterCam(loop, cam_new, sip.local_port(), kDev1, 21, 3600));
        EXPECT_EQ(sink1.error_count, 1);
        EXPECT_EQ(sink2.error_count, 1);
        EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
        EXPECT_EQ(pool.FreeCount(), initial_free);

        // Old peer should have received best-effort BYE
        gb28181::SipMessage old_bye;
        EXPECT_TRUE(RecvOneSip(loop, cam_old, old_bye, 150));
        EXPECT_EQ(old_bye.method, std::string("BYE"));
    }

    sip.Stop();
}

// Test 5: Review regressions — re-entrant Unsubscribe inside OnStreamReady enters IdleWait (not immediate kill),
//         last viewer leaving during Inviting sends CANCEL, bind-collision skips occupied port,
//         PortPool exhaustion -> 503, and ~StreamManager safe teardown ignoring re-entrant Subscribe.
void TestReviewRegressions() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";
    sip_cfg.invite_t1_ms = 200;

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    // Pre-occupy port 18400 with an external UDP socket to verify bind-retry skips it
    int blocker_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in baddr{};
    baddr.sin_family = AF_INET;
    baddr.sin_addr.s_addr = INADDR_ANY;
    baddr.sin_port = ::htons(18400);
    const bool blocked_first = (::bind(blocker_fd, reinterpret_cast<const sockaddr*>(&baddr), sizeof(baddr)) == 0);

    gb28181::PortPool pool(18400, 18402); // Only 2 ports: 18400 (occupied) and 18402 (free)
    const size_t initial_free = pool.FreeCount();

    UdpPeer cam1, cam2;
    EXPECT_TRUE(RegisterCam(loop, cam1, sip.local_port(), kDev1, 1));
    EXPECT_TRUE(RegisterCam(loop, cam2, sip.local_port(), kDev2, 1));

    {
        gb28181::StreamManagerConfig mgr_cfg;
        mgr_cfg.invite_timeout_ms = 500;
        mgr_cfg.upstream_timeout_ms = 2000;
        mgr_cfg.idle_timeout_ms = 120;
        gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

        // (A) Last viewer unsubscribes during Inviting -> sends CANCEL & reclaims port once
        {
            FakeSink s_early;
            EXPECT_TRUE(mgr.Subscribe(kDev1, &s_early));
            gb28181::SipMessage inv;
            EXPECT_TRUE(RecvOneSip(loop, cam1, inv));
            EXPECT_EQ(inv.method, std::string("INVITE"));
            if (blocked_first) {
                gb28181::GbSdpInfo sdp;
                EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, sdp));
                EXPECT_EQ(sdp.port, static_cast<uint16_t>(18402)); // Skipped occupied 18400!
            }
            mgr.Unsubscribe(kDev1, &s_early);
            gb28181::SipMessage cancel_msg;
            EXPECT_TRUE(RecvOneSip(loop, cam1, cancel_msg));
            EXPECT_EQ(cancel_msg.method, std::string("CANCEL"));
            EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
            EXPECT_EQ(pool.FreeCount(), initial_free);
        }

        // (B) Sole cold-start viewer unsubscribes inside OnStreamReady -> must see Streaming & enter IdleWait
        {
            FakeSink s_reent;
            std::string state_in_ready;
            s_reent.on_ready_cb = [&]() {
                if (auto st = mgr.FindStreamStats(kDev1)) {
                    state_in_ready = st->state;
                }
                mgr.Unsubscribe(kDev1, &s_reent);
            };
            EXPECT_TRUE(mgr.Subscribe(kDev1, &s_reent));
            gb28181::SipMessage inv;
            EXPECT_TRUE(RecvOneSip(loop, cam1, inv));
            gb28181::GbSdpInfo sdp;
            EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, sdp));
            EXPECT_TRUE(cam1.SendStr(sip.local_port(), Make200OkWithSdp(inv, kDev1, sdp.ssrc, "reent-t")));
            gb28181::SipMessage ack;
            EXPECT_TRUE(RecvOneSip(loop, cam1, ack));

            const auto r1 = BuildRtpPacket(1, 9000, sdp.ssrc, BuildPsFrameBytes(true, 9000));
            const auto r2 = BuildRtpPacket(2, 12600, sdp.ssrc, BuildPsFrameBytes(false, 12600));
            cam1.SendTo(sdp.port, r1.data(), r1.size());
            cam1.SendTo(sdp.port, r2.data(), r2.size());
            RunForMs(loop, 40);

            EXPECT_EQ(state_in_ready, std::string("Streaming"));
            // Stream MUST still be alive in IdleWait (NOT immediately killed!)
            EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(1));
            auto st_after = mgr.FindStreamStats(kDev1);
            EXPECT_TRUE(st_after.has_value() && st_after->state == "IdleWait");

            // Wait for IdleWait expiry -> BYE + port restored
            gb28181::SipMessage bye;
            EXPECT_TRUE(RecvOneSip(loop, cam1, bye, 300));
            EXPECT_EQ(bye.method, std::string("BYE"));
            EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
            EXPECT_EQ(pool.FreeCount(), initial_free);
        }

        // (C) PortPool exhaustion (1-port pool) -> 2nd stream gets 503; ~StreamManager tears down active stream
        //     safely even if sink tries to re-Subscribe inside OnStreamError!
        {
            gb28181::PortPool tiny_pool(18420, 18420); // Exactly 1 even port
            FakeSink s1, s2;
            {
                gb28181::StreamManager tiny_mgr(loop, sip, tiny_pool, mgr_cfg);
                s1.on_error_cb = [&](int) {
                    // Re-entrant Subscribe during ~StreamManager must safely return false (no UAF/leak)
                    EXPECT_TRUE(!tiny_mgr.Subscribe(kDev1, &s1));
                };
                EXPECT_TRUE(tiny_mgr.Subscribe(kDev1, &s1));
                EXPECT_EQ(tiny_pool.FreeCount(), static_cast<size_t>(0));

                EXPECT_TRUE(!tiny_mgr.Subscribe(kDev2, &s2));
                EXPECT_EQ(s2.error_count, 1);
                EXPECT_EQ(s2.last_error_status, 503);
            }
            EXPECT_EQ(s1.error_count, 1);
            EXPECT_EQ(s1.last_error_status, 503);
            EXPECT_EQ(tiny_pool.FreeCount(), static_cast<size_t>(1));
        }
    }

    if (blocker_fd >= 0) {
        ::close(blocker_fd);
    }
    EXPECT_EQ(pool.FreeCount(), initial_free);
    sip.Stop();
}

// Test 6: Ticket 12 Cycle 3 — H.265 + G.711A PSM stream through StreamSession -> OnVideoConfig -> StreamStatsSnapshot codec fields
void TestH265StreamSessionAndApiCodecSnapshot() {
    gb28181::EventLoop loop;
    gb28181::SipServerConfig sip_cfg;
    sip_cfg.bind_ip = "127.0.0.1";
    sip_cfg.bind_port = 0;
    sip_cfg.realm = kRealm;
    sip_cfg.server_id = kServerId;
    sip_cfg.public_ip = "127.0.0.1";
    sip_cfg.password = "";

    gb28181::SipServer sip(loop, sip_cfg);
    EXPECT_TRUE(sip.Start());

    gb28181::PortPool pool(18500, 18510);
    const size_t initial_free = pool.FreeCount();

    gb28181::StreamManagerConfig mgr_cfg;
    mgr_cfg.invite_timeout_ms = 500;
    mgr_cfg.upstream_timeout_ms = 500;
    mgr_cfg.idle_timeout_ms = 120;
    gb28181::StreamManager mgr(loop, sip, pool, mgr_cfg);

    UdpPeer cam;
    EXPECT_TRUE(RegisterCam(loop, cam, sip.local_port(), kDev1, 1));

    struct H265CaptureSink : public gb28181::MediaSink {
        int ready_count{0};
        std::vector<gb28181::VideoConfig> configs;
        std::vector<gb28181::MediaFramePtr> frames;
        void OnSequenceHeader(const std::vector<uint8_t>&, const std::vector<uint8_t>&) override {}
        void OnVideoConfig(const gb28181::VideoConfig& cfg) override { configs.push_back(cfg); }
        void OnVideoFrame(const gb28181::MediaFramePtr& f) override { frames.push_back(f); }
        void OnStreamReady() override { ++ready_count; }
        void OnStreamError(int, const char*) override {}
    } sink;

    EXPECT_TRUE(mgr.Subscribe(kDev1, &sink));
    gb28181::SipMessage inv;
    EXPECT_TRUE(RecvOneSip(loop, cam, inv));
    gb28181::GbSdpInfo sdp;
    EXPECT_TRUE(gb28181::ParseGbSdp(inv.body, sdp));
    EXPECT_TRUE(cam.SendStr(sip.local_port(), Make200OkWithSdp(inv, kDev1, sdp.ssrc, "h265-t")));
    gb28181::SipMessage ack;
    EXPECT_TRUE(RecvOneSip(loop, cam, ack));

    // Build PS pack with PSM (0x24 H.265 + 0x90 G.711A) + H.265 VPS/SPS/PPS/IDR + TRAIL_N
    const std::vector<uint8_t> psm = {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x24, 0xE0, 0x00, 0x00,
        0x90, 0xC0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    const std::vector<uint8_t> idr_es = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x60, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x40,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0xAA, 0xBB
    };
    const std::vector<uint8_t> p_es = {
        0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0xCC, 0xDD
    };

    std::vector<uint8_t> ps1;
    gb28181_test::AppendBytes(ps1, gb28181_test::SpecC1PackHeader());
    gb28181_test::AppendBytes(ps1, psm);
    gb28181_test::AppendBytes(ps1, gb28181_test::BuildPes(0xE0, 9000, std::nullopt, idr_es));
    std::vector<uint8_t> ps2;
    gb28181_test::AppendBytes(ps2, gb28181_test::SpecC1PackHeader());
    gb28181_test::AppendBytes(ps2, gb28181_test::BuildPes(0xE0, 12600, std::nullopt, p_es));

    const auto r1 = BuildRtpPacket(1, 9000, sdp.ssrc, ps1);
    const auto r2 = BuildRtpPacket(2, 12600, sdp.ssrc, ps2);
    cam.SendTo(sdp.port, r1.data(), r1.size());
    cam.SendTo(sdp.port, r2.data(), r2.size());
    RunForMs(loop, 40);

    EXPECT_EQ(sink.ready_count, 1);
    EXPECT_EQ(sink.configs.size(), static_cast<size_t>(1));
    if (!sink.configs.empty()) {
        EXPECT_TRUE(sink.configs[0].video_codec == gb28181::VideoCodec::H265);
        EXPECT_TRUE(sink.configs[0].audio_codec == gb28181::AudioCodec::G711A);
        EXPECT_TRUE((sink.configs[0].vps == std::vector<uint8_t>{0x40, 0x01, 0x0C, 0x80}));
    }
    EXPECT_TRUE(!sink.frames.empty());
    if (!sink.frames.empty()) {
        EXPECT_TRUE(sink.frames[0]->codec == gb28181::VideoCodec::H265);
        EXPECT_TRUE(sink.frames[0]->is_keyframe);
    }

    const auto snap = mgr.FindStreamStats(kDev1);
    EXPECT_TRUE(snap.has_value());
    if (snap.has_value()) {
        EXPECT_EQ(snap->video_codec, std::string("h265"));
        EXPECT_EQ(snap->audio_codec, std::string("pcma"));
    }

    mgr.Unsubscribe(kDev1, &sink);
    gb28181::SipMessage bye;
    EXPECT_TRUE(RecvOneSip(loop, cam, bye, 300));
    EXPECT_EQ(bye.method, std::string("BYE"));
    EXPECT_EQ(mgr.ActiveStreamCount(), static_cast<size_t>(0));
    EXPECT_EQ(pool.FreeCount(), initial_free);
    sip.Stop();
}

} // namespace

int main() {
    TestColdStartCoalesceSsrcOverrideAndIdleWait();
    TestFaultBranchesSingleReclaim();
    TestParallelStreamIsolationOnUpstreamSilence();
    TestDeviceOfflineAndSupersededTeardown();
    TestReviewRegressions();
    TestH265StreamSessionAndApiCodecSnapshot();

    if (g_failures == 0) {
        std::cout << "[PASS] test_stream_manager\n";
        return 0;
    }
    std::cerr << "[FAIL] test_stream_manager: " << g_failures << " failures\n";
    return 1;
}
