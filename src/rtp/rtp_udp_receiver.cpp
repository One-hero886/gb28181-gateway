#include "rtp/rtp_udp_receiver.h"

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <utility>

namespace gb28181 {

RtpUdpReceiver::RtpUdpReceiver(EventLoop& loop,
                               uint16_t port,
                               uint32_t expected_ssrc,
                               RtpReorderBuffer::OrderedCallback on_ordered,
                               size_t reorder_window,
                               uint64_t reorder_timeout_ms,
                               int recv_buf_bytes)
    : loop_(loop),
      port_(port),
      expected_ssrc_(expected_ssrc),
      poll_interval_ms_(std::min<uint64_t>(10, std::max<uint64_t>(1, reorder_timeout_ms / 4))),
      recv_buf_bytes_(recv_buf_bytes),
      reorder_(std::move(on_ordered), reorder_window, reorder_timeout_ms) {}

RtpUdpReceiver::~RtpUdpReceiver() {
    Stop();
    if (destroyed_flag_) {
        *destroyed_flag_ = true;
    }
}

bool RtpUdpReceiver::Start() {
    if (fd_ >= 0) return true;

    fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) return false;

    // Do not set SO_REUSEADDR on unicast UDP (ADR-0003): UDP has no TIME_WAIT, and SO_REUSEADDR
    // lets bind() silently overlap another UDP socket instead of triggering StreamManager's port skip.
    if (recv_buf_bytes_ > 0) {
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &recv_buf_bytes_, sizeof(recv_buf_bytes_));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd_);
        fd_ = -1;
        return false;
    }

    if (!loop_.AddFd(fd_, EPOLLIN, [this](uint32_t) { OnReadable(); })) {
        close(fd_);
        fd_ = -1;
        return false;
    }

    timer_id_ = loop_.RunEvery(poll_interval_ms_, [this]() {
        reorder_.CheckTimeout(EventLoop::NowMs());
    });
    return true;
}

void RtpUdpReceiver::Stop() {
    if (timer_id_ != 0) {
        loop_.CancelTimer(timer_id_);
        timer_id_ = 0;
    }
    if (fd_ >= 0) {
        loop_.DelFd(fd_);
        close(fd_);
        fd_ = -1;
    }
    reorder_.Reset();
}

void RtpUdpReceiver::OnReadable() {
    // Cap reads per tick so a UDP flood on one port cannot starve other streams/timers
    constexpr int kMaxPacketsPerTick = 256;
    uint8_t buf[65536];

    bool destroyed = false;
    bool* prev = destroyed_flag_;
    destroyed_flag_ = &destroyed;

    for (int i = 0; i < kMaxPacketsPerTick && fd_ >= 0; ++i) {
        const ssize_t n = recvfrom(fd_, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) continue;

        RtpPacketView pkt{};
        if (!ParseRtpPacket(buf, static_cast<size_t>(n), pkt)) {
            bad_packets_++;
            continue;
        }
        if (expected_ssrc_ != 0 && pkt.ssrc != expected_ssrc_) {
            ssrc_mismatches_++;
            continue;
        }
        reorder_.Push(pkt, EventLoop::NowMs());
        if (destroyed) {
            if (prev) *prev = true;
            return;
        }
    }

    destroyed_flag_ = prev;
}

} // namespace gb28181
