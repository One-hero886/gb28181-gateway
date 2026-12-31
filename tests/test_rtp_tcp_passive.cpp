#include "reactor/event_loop.h"
#include "rtp/rfc4571_framer.h"
#include "rtp/rtp_tcp_passive_receiver.h"

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using gb28181::BuildRfc4571Frame;
using gb28181::EventLoop;
using gb28181::RtpTcpPassiveReceiver;

namespace {

std::vector<uint8_t> MakeRtp(uint16_t seq, uint32_t ts, uint32_t ssrc,
                             const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80u;
    pkt[1] = 0x60u;
    pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
    pkt[3] = static_cast<uint8_t>(seq & 0xFFu);
    pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFFu);
    pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFFu);
    pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFFu);
    pkt[7] = static_cast<uint8_t>(ts & 0xFFu);
    pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
    pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
    pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
    pkt[11] = static_cast<uint8_t>(ssrc & 0xFFu);
    std::memcpy(pkt.data() + 12, payload.data(), payload.size());
    return pkt;
}

int ConnectBlockingLoopback(uint16_t port, int* out_errno = nullptr) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (out_errno) *out_errno = errno;
        ::close(fd);
        return -1;
    }
    return fd;
}

void SendAll(int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n > 0) off += static_cast<size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
}

// 1. Accept closes listen_fd (rejecting 2nd conn), NAT peer-IP mismatch only logs + SSRC filters, fragmented RFC 4571
void TestAcceptSingleConnNatIpMismatchAndSsrc() {
    EventLoop loop;
    constexpr uint32_t kSsrc1 = 0x05F5E101u;
    constexpr uint32_t kSsrc2 = 0x05F5E102u;

    std::vector<std::vector<uint8_t>> received;
    std::string err_reason;

    RtpTcpPassiveReceiver rx(
        loop, /*port=*/0, kSsrc1,
        [&](uint16_t, uint32_t, const uint8_t* p, size_t n) {
            received.emplace_back(p, p + n);
            if (received.size() == 1) {
                rx.SetExpectedSsrc(kSsrc2);
            } else if (received.size() == 2) {
                loop.Quit();
            }
        },
        [&](const char* reason) {
            err_reason = reason ? reason : "";
            loop.Quit();
        },
        /*expected_peer_ip=*/"203.0.113.9",
        4 * 1024 * 1024, 256, "127.0.0.1");

    assert(rx.Start());
    assert(rx.listen_fd() >= 0);
    const uint16_t bound_port = rx.port();
    assert(bound_port != 0);

    int c1 = ConnectBlockingLoopback(bound_port);
    assert(c1 >= 0);

    bool checked_second_conn = false;
    bool sent_second_pkt = false;
    const auto pkt_bad_ssrc = BuildRfc4571Frame(
        MakeRtp(1, 3600, 0x11111111u, {0xAA, 0xBB}).data(), 14);
    const auto pkt_ok1_raw = MakeRtp(2, 7200, kSsrc1, {0x00, 0x00, 0x01, 0xBA, 0x44});
    const auto pkt_ok1 = BuildRfc4571Frame(pkt_ok1_raw.data(), pkt_ok1_raw.size());
    const auto pkt_ok2_raw = MakeRtp(3, 10800, kSsrc2, {0xDE, 0xAD, 0xBE, 0xEF});
    const auto pkt_ok2 = BuildRfc4571Frame(pkt_ok2_raw.data(), pkt_ok2_raw.size());

    const auto tick = loop.RunEvery(15, [&]() {
        if (!checked_second_conn && rx.peer_fd() >= 0) {
            checked_second_conn = true;
            // listen_fd MUST be closed immediately after 1st accept -> 2nd connect fails ECONNREFUSED
            assert(rx.listen_fd() == -1);
            int err2 = 0;
            int c2 = ConnectBlockingLoopback(bound_port, &err2);
            assert(c2 < 0);
            assert(err2 == ECONNREFUSED);

            // Send bad SSRC + fragmented valid packet (1 byte at a time across length header)
            SendAll(c1, pkt_bad_ssrc.data(), pkt_bad_ssrc.size());
            SendAll(c1, pkt_ok1.data(), 1);
            SendAll(c1, pkt_ok1.data() + 1, 2);
            SendAll(c1, pkt_ok1.data() + 3, pkt_ok1.size() - 3);
        }
        if (received.size() == 1 && !sent_second_pkt) {
            sent_second_pkt = true;
            SendAll(c1, pkt_ok2.data(), pkt_ok2.size());
        }
    });
    const auto guard = loop.RunAfter(2000, [&]() { loop.Quit(); });
    loop.Run();
    loop.CancelTimer(tick);
    loop.CancelTimer(guard);

    assert(err_reason.empty());
    assert(received.size() == 2);
    assert((received[0] == std::vector<uint8_t>{0x00, 0x00, 0x01, 0xBA, 0x44}));
    assert((received[1] == std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));
    assert(rx.peer_ip() == "127.0.0.1");
    const auto st = rx.Stats();
    assert(st.peer_ip_mismatches == 1);
    assert(st.ssrc_mismatches == 1);
    assert(st.total_received == 2);

    rx.Stop();
    assert(rx.peer_ip().empty());
    ::close(c1);
}

// 2. Per-tick max_frames budget drains all coalesced frames AND catches trailing illegal length immediately
void TestPerTickBudgetContinuation() {
    {
        EventLoop loop;
        std::vector<uint16_t> seqs;

        RtpTcpPassiveReceiver rx(
            loop, /*port=*/0, 0x05F5E101u,
            [&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
                seqs.push_back(seq);
                if (seqs.size() == 10) loop.Quit();
            },
            [&](const char*) { loop.Quit(); },
            "", 4 * 1024 * 1024, /*max_frames_per_tick=*/3, "127.0.0.1");

        assert(rx.Start());
        int c = ConnectBlockingLoopback(rx.port());
        assert(c >= 0);

        std::vector<uint8_t> burst;
        for (uint16_t i = 0; i < 10; ++i) {
            const auto rtp = MakeRtp(static_cast<uint16_t>(100 + i), i * 3600u, 0x05F5E101u, {0x01, 0x02});
            const auto f = BuildRfc4571Frame(rtp.data(), rtp.size());
            burst.insert(burst.end(), f.begin(), f.end());
        }
        SendAll(c, burst.data(), burst.size());

        const auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(guard);

        assert(seqs.size() == 10);
        for (uint16_t i = 0; i < 10; ++i) assert(seqs[i] == static_cast<uint16_t>(100 + i));
        rx.Stop();
        ::close(c);
    }

    // Regression for review Must-fix #1: exactly max_frames_per_tick valid frames + trailing illegal length (<12)
    // in ONE TCP write must schedule drain and trigger on_error immediately (never stall!).
    {
        EventLoop loop;
        size_t ok_frames = 0;
        std::string err_reason;

        RtpTcpPassiveReceiver rx(
            loop, /*port=*/0, 0x05F5E101u,
            [&](uint16_t, uint32_t, const uint8_t*, size_t) { ++ok_frames; },
            [&](const char* reason) {
                err_reason = reason ? reason : "";
                loop.Quit();
            },
            "", 4 * 1024 * 1024, /*max_frames_per_tick=*/3, "127.0.0.1");

        assert(rx.Start());
        int c = ConnectBlockingLoopback(rx.port());
        assert(c >= 0);

        std::vector<uint8_t> burst;
        for (uint16_t i = 0; i < 3; ++i) {
            const auto rtp = MakeRtp(static_cast<uint16_t>(200 + i), i * 3600u, 0x05F5E101u, {0xAA});
            const auto f = BuildRfc4571Frame(rtp.data(), rtp.size());
            burst.insert(burst.end(), f.begin(), f.end());
        }
        // Append illegal 5-byte frame header immediately after the 3rd frame and keep socket open silent.
        const uint8_t bad_tail[7] = {0x00, 0x05, 1, 2, 3, 4, 5};
        burst.insert(burst.end(), bad_tail, bad_tail + sizeof(bad_tail));
        SendAll(c, burst.data(), burst.size());

        const auto guard = loop.RunAfter(500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(guard);

        assert(ok_frames == 3);
        assert(!err_reason.empty());
        rx.Stop();
        ::close(c);
    }
}

// 3. Framing error / malformed RTP / FIN / RST trigger on_error + self-destroy inside callbacks (0 UAF)
void TestErrorIsolationAndSelfDestruct() {
    auto run_error_case = [](auto trigger_fn) {
        EventLoop loop;
        bool got_error = false;
        std::unique_ptr<RtpTcpPassiveReceiver> rx;
        rx = std::make_unique<RtpTcpPassiveReceiver>(
            loop, /*port=*/0, 0x05F5E101u,
            [](uint16_t, uint32_t, const uint8_t*, size_t) {},
            [&](const char*) {
                got_error = true;
                // Destroy receiver re-entrantly inside on_error to prove 0 UAF under ASan
                rx.reset();
                loop.Quit();
            },
            "", 4 * 1024 * 1024, 256, "127.0.0.1");
        assert(rx->Start());
        int c = ConnectBlockingLoopback(rx->port());
        assert(c >= 0);
        trigger_fn(c);
        const auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(guard);
        assert(got_error);
        assert(rx == nullptr);
        if (c >= 0) ::close(c);
    };

    // 3a. Illegal RFC 4571 length (< 12)
    run_error_case([](int& c) {
        const uint8_t bad_len[7] = {0x00, 0x05, 1, 2, 3, 4, 5};
        SendAll(c, bad_len, sizeof(bad_len));
    });

    // 3b. Malformed RTP packet (V=1) inside valid RFC 4571 length
    run_error_case([](int& c) {
        uint8_t bad_rtp[14] = {0x00, 0x0C, 0x40, 0x60, 0, 1, 0, 0, 0, 0, 1, 2, 3, 4};
        SendAll(c, bad_rtp, sizeof(bad_rtp));
    });

    // 3c. Peer TCP FIN
    run_error_case([](int& c) {
        ::close(c);
        c = -1;
    });

    // 3d. Peer TCP RST (SO_LINGER {1, 0})
    run_error_case([](int& c) {
        linger lg{1, 0};
        ::setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        ::close(c);
        c = -1;
    });

    // 3e. Self-destroy directly inside on_payload while more coalesced frames remain
    {
        EventLoop loop;
        int payload_calls = 0;
        std::unique_ptr<RtpTcpPassiveReceiver> rx;
        rx = std::make_unique<RtpTcpPassiveReceiver>(
            loop, /*port=*/0, 0x05F5E101u,
            [&](uint16_t, uint32_t, const uint8_t*, size_t) {
                ++payload_calls;
                rx.reset(); // Must immediately abort loop over remaining buffered frames (0 UAF)
                loop.Quit();
            },
            [&](const char*) { loop.Quit(); },
            "", 4 * 1024 * 1024, 256, "127.0.0.1");
        assert(rx->Start());
        int c = ConnectBlockingLoopback(rx->port());
        assert(c >= 0);

        const auto r1 = MakeRtp(1, 3600, 0x05F5E101u, {0xAA});
        const auto r2 = MakeRtp(2, 7200, 0x05F5E101u, {0xBB});
        auto f1 = BuildRfc4571Frame(r1.data(), r1.size());
        auto f2 = BuildRfc4571Frame(r2.data(), r2.size());
        f1.insert(f1.end(), f2.begin(), f2.end());
        SendAll(c, f1.data(), f1.size());

        const auto guard = loop.RunAfter(1500, [&]() { loop.Quit(); });
        loop.Run();
        loop.CancelTimer(guard);
        assert(payload_calls == 1);
        assert(rx == nullptr);
        ::close(c);
    }
}

} // namespace

int main() {
    TestAcceptSingleConnNatIpMismatchAndSsrc();
    TestPerTickBudgetContinuation();
    TestErrorIsolationAndSelfDestruct();
    std::cout << "test_rtp_tcp_passive PASSED\n";
    return 0;
}
