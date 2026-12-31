#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "rtp/rtp_udp_receiver.h"

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using gb28181::EventLoop;
using gb28181::PortPool;
using gb28181::RtpUdpReceiver;

namespace {

std::vector<uint8_t> MakeRtpPacket(uint16_t seq, uint32_t ts, uint32_t ssrc, uint8_t payload_byte) {
    std::vector<uint8_t> pkt(13, 0);
    pkt[0] = 0x80; // V=2
    pkt[1] = 96;   // PT=96 (GB28181 PS)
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
    pkt[12] = payload_byte;
    return pkt;
}

} // namespace

int main() {
    // 1. EventLoop timerfd: RunEvery, CancelTimer, and Quit stopping same-tick timers
    {
        EventLoop loop;
        int ticks = 0;
        bool cancelled_fired = false;
        bool after_quit_fired = false;

        auto cancelled_id = loop.RunAfter(25, [&]() { cancelled_fired = true; });
        loop.CancelTimer(cancelled_id);

        loop.RunEvery(15, [&]() {
            ticks++;
            if (ticks >= 3) {
                loop.Quit();
            }
        });
        // Same deadline as 3rd tick or earlier won't fire after Quit
        loop.RunAfter(50, [&]() { after_quit_fired = true; });

        loop.Run();
        assert(ticks == 3);
        assert(!cancelled_fired);
        assert(!after_quit_fired);
    }

    // 1b. Regression: Quit() inside one due timer must re-queue sibling due repeating/one-shot timers for next Run()
    {
        EventLoop loop;
        int sibling_ticks = 0;
        loop.RunAfter(20, [&]() { loop.Quit(); });
        loop.RunEvery(20, [&]() {
            ++sibling_ticks;
            if (sibling_ticks >= 2) {
                loop.Quit();
            }
        });
        loop.Run(); // First Run quits on the 20ms one-shot timer; sibling RunEvery(20) MUST NOT be dropped!
        auto guard = loop.RunAfter(300, [&]() { loop.Quit(); });
        loop.Run(); // Second Run must receive sibling_ticks >= 2!
        loop.CancelTimer(guard);
        assert(sibling_ticks >= 2);
    }

    // 2. EventLoop ModFd (EPOLLOUT toggle), DelFd, and same-batch fd reuse token safety
    {
        EventLoop loop;
        int sp[2] = {-1, -1};
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0);

        int out_events = 0;
        assert(loop.AddFd(sp[0], EPOLLIN, [&](uint32_t ev) {
            if (ev & EPOLLOUT) {
                out_events++;
                // Disable EPOLLOUT via ModFd; must not fire again
                assert(loop.ModFd(sp[0], EPOLLIN));
            }
        }));
        assert(loop.ModFd(sp[0], EPOLLIN | EPOLLOUT));
        loop.RunAfter(30, [&]() {
            loop.DelFd(sp[0]);
            loop.Quit();
        });
        loop.Run();
        assert(out_events == 1);
        close(sp[0]);
        close(sp[1]);

        // Same-batch fd reuse: two sockets ready simultaneously; cb1 closes fd2 and opens a new socket reusing fd2
        EventLoop loop2;
        int p1[2] = {-1, -1}, p2[2] = {-1, -1};
        assert(pipe(p1) == 0 && pipe(p2) == 0);
        assert(write(p1[1], "a", 1) == 1);
        assert(write(p2[1], "b", 1) == 1);

        int old_fd2 = p2[0];
        bool new_fd_misdelivered = false;
        int replacement_fd = -1;

        assert(loop2.AddFd(p1[0], EPOLLIN, [&](uint32_t) {
            char c = 0;
            (void)read(p1[0], &c, 1);
            loop2.DelFd(old_fd2);
            close(old_fd2);
            // Open a fresh socket that reuses old_fd2 integer and has NO data ready
            replacement_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            assert(replacement_fd == old_fd2);
            assert(loop2.AddFd(replacement_fd, EPOLLIN, [&](uint32_t) {
                new_fd_misdelivered = true;
            }));
            loop2.RunAfter(20, [&]() { loop2.Quit(); });
        }));
        assert(loop2.AddFd(p2[0], EPOLLIN, [&](uint32_t) {
            // If p2 fires first, still drain cleanly
            char c = 0;
            (void)read(p2[0], &c, 1);
        }));

        loop2.Run();
        if (replacement_fd >= 0) {
            loop2.DelFd(replacement_fd);
            close(replacement_fd);
        }
        loop2.DelFd(p1[0]);
        close(p1[0]); close(p1[1]);
        close(p2[1]);
        assert(!new_fd_misdelivered);
    }

    // 3. Live loopback UDP -> EventLoop -> RtpUdpReceiver (SO_RCVBUF, SSRC, 65535->0 reorder, 40ms timeout)
    {
        EventLoop loop;
        PortPool pool(10000, 20000);
        auto port_opt = pool.AcquireEvenPort();
        assert(port_opt.has_value());
        const uint16_t port = *port_opt;
        const uint32_t kSsrc = 0x05F5E101u;

        std::string delivered;
        RtpUdpReceiver receiver(
            loop, port, kSsrc,
            [&](uint16_t, uint32_t, const uint8_t* payload, size_t len) {
                if (len == 1) delivered.push_back(static_cast<char>(payload[0]));
                if (delivered.size() == 5) {
                    loop.Quit();
                }
            },
            64, 40, 4 * 1024 * 1024);

        assert(receiver.Start());

        int actual_rcvbuf = 0;
        socklen_t optlen = sizeof(actual_rcvbuf);
        assert(getsockopt(receiver.fd(), SOL_SOCKET, SO_RCVBUF, &actual_rcvbuf, &optlen) == 0);
        assert(actual_rcvbuf >= 200000);

        int sender = socket(AF_INET, SOCK_DGRAM, 0);
        assert(sender >= 0);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        auto send_raw = [&](const std::vector<uint8_t>& buf) {
            ssize_t n = sendto(sender, buf.data(), buf.size(), 0,
                               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            assert(n == static_cast<ssize_t>(buf.size()));
        };

        loop.RunAfter(500, [&]() { loop.Quit(); });
        loop.RunAfter(10, [&]() {
            send_raw({'b', 'a', 'd'});
            send_raw(MakeRtpPacket(10, 1000, 0x99999999u, 'X'));
            send_raw(MakeRtpPacket(65534, 45000, kSsrc, 'A'));
            send_raw(MakeRtpPacket(1,     45000, kSsrc, 'D'));
            send_raw(MakeRtpPacket(0,     45000, kSsrc, 'C'));
            send_raw(MakeRtpPacket(65535, 45000, kSsrc, 'B'));
            send_raw(MakeRtpPacket(3,     48600, kSsrc, 'E'));
        });

        loop.Run();
        close(sender);
        receiver.Stop();
        pool.Release(port);

        assert(delivered == "ABCDE");
        assert(receiver.bad_packets() == 1);
        assert(receiver.ssrc_mismatches() == 1);
        assert(receiver.stats().wrap_arounds == 1);
        assert(receiver.stats().reordered_recovered == 3);
        assert(receiver.stats().lost_packets == 1);
        assert(pool.FreeCount() == 5001);
    }

    // 4. Re-entrancy safety: destroying RtpUdpReceiver inside on_ordered_ must not trigger ASan UAF
    {
        EventLoop loop;
        PortPool pool(10000, 20000);
        const uint16_t port = *pool.AcquireEvenPort();
        const uint32_t kSsrc = 0x05F5E101u;

        int callback_count = 0;
        std::unique_ptr<RtpUdpReceiver> recv;
        recv = std::make_unique<RtpUdpReceiver>(
            loop, port, kSsrc,
            [&](uint16_t, uint32_t, const uint8_t*, size_t) {
                callback_count++;
                recv.reset(); // Destroy receiver synchronously inside callback!
                loop.Quit();
            });
        assert(recv->Start());

        int sender = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        loop.RunAfter(300, [&]() { loop.Quit(); });
        loop.RunAfter(10, [&]() {
            auto p0 = MakeRtpPacket(10, 45000, kSsrc, 'A');
            auto p1 = MakeRtpPacket(11, 45000, kSsrc, 'B');
            (void)sendto(sender, p0.data(), p0.size(), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            (void)sendto(sender, p1.data(), p1.size(), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        });

        loop.Run();
        close(sender);
        pool.Release(port);
        assert(callback_count == 1); // Destroyed on first packet, must NOT fire on second!
    }

    std::cout << "test_event_loop_rtp PASSED\n";
    return 0;
}
