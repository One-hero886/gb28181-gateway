#include "rtp/rtp_tcp_passive_receiver.h"

#include "rtp/rtp_packet.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace gb28181 {
namespace {

struct DestroyGuard {
    bool** slot;
    bool* prev;
    bool destroyed{false};

    explicit DestroyGuard(bool*& flag_slot) : slot(&flag_slot), prev(flag_slot) {
        *slot = &destroyed;
    }
    ~DestroyGuard() {
        if (destroyed) {
            if (prev != nullptr) {
                *prev = true;
            }
        } else {
            *slot = prev;
        }
    }
};

} // namespace

RtpTcpPassiveReceiver::RtpTcpPassiveReceiver(EventLoop& loop,
                                             uint16_t port,
                                             uint32_t expected_ssrc,
                                             PayloadCallback on_payload,
                                             ErrorCallback on_error,
                                             std::string expected_peer_ip,
                                             int recv_buf_bytes,
                                             size_t max_frames_per_tick,
                                             std::string bind_ip)
    : loop_(loop),
      port_(port),
      expected_ssrc_(expected_ssrc),
      on_payload_(std::move(on_payload)),
      on_error_(std::move(on_error)),
      expected_peer_ip_(std::move(expected_peer_ip)),
      recv_buf_bytes_(recv_buf_bytes),
      max_frames_per_tick_(std::max<size_t>(1, max_frames_per_tick)),
      bind_ip_(std::move(bind_ip)) {}

RtpTcpPassiveReceiver::~RtpTcpPassiveReceiver() {
    if (destroyed_flag_ != nullptr) {
        *destroyed_flag_ = true;
    }
    Stop();
}

bool RtpTcpPassiveReceiver::Start() {
    if (listen_fd_ >= 0 || peer_fd_ >= 0) {
        return true;
    }

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    // TCP requires SO_REUSEADDR so rapid port-pool reuse does not fail on TIME_WAIT.
    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    // Set SO_RCVBUF on listen_fd BEFORE listen() so Linux computes TCP Window Scale (wscale)
    // during the 3-way handshake and accepted sockets inherit it.
    if (recv_buf_bytes_ > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recv_buf_bytes_, sizeof(recv_buf_bytes_));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    if (bind_ip_.empty() || bind_ip_ == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, bind_ip_.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 4) != 0) {
        ::close(fd);
        return false;
    }

    if (port_ == 0) {
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(fd);
            return false;
        }
        port_ = ntohs(addr.sin_port);
    }

    listen_fd_ = fd;
    error_reported_ = false;
    if (!loop_.AddFd(listen_fd_, EPOLLIN, [this](uint32_t) { OnAccept(); })) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    return true;
}

void RtpTcpPassiveReceiver::Stop() {
    CancelDrainTimer();
    if (listen_fd_ >= 0) {
        loop_.DelFd(listen_fd_);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (peer_fd_ >= 0) {
        loop_.DelFd(peer_fd_);
        ::close(peer_fd_);
        peer_fd_ = -1;
    }
    peer_ip_.clear();
    framer_.Reset();
}

void RtpTcpPassiveReceiver::SetExpectedSsrc(uint32_t ssrc) {
    expected_ssrc_ = ssrc;
}

void RtpTcpPassiveReceiver::OnAccept() {
    if (listen_fd_ < 0) {
        return;
    }

    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int pfd = ::accept4(listen_fd_,
                              reinterpret_cast<sockaddr*>(&peer),
                              &peer_len,
                              SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (pfd < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR || err == ECONNABORTED) {
            return;
        }
        // Fail fast on EMFILE/ENFILE/etc. to prevent level-triggered EPOLLIN 100% CPU busy-spin.
        ReportError("TCP Accept Error");
        return;
    }

    // ADR-0005: Accept at most one inbound device connection and close listen_fd immediately.
    loop_.DelFd(listen_fd_);
    ::close(listen_fd_);
    listen_fd_ = -1;

    char ip_buf[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf)) != nullptr) {
        peer_ip_.assign(ip_buf);
    }

    // NAT devices may originate TCP media from a different IP than SIP REGISTER:
    // log mismatch for diagnostics, but rely on SSRC filtering rather than hard-rejecting.
    if (!expected_peer_ip_.empty() && peer_ip_ != expected_peer_ip_) {
        ++stats_.peer_ip_mismatches;
        std::fprintf(stderr,
                     "level=warn event=tcp_peer_ip_mismatch port=%u expected_ip=%s actual_ip=%s\n",
                     static_cast<unsigned>(port_),
                     expected_peer_ip_.c_str(),
                     peer_ip_.c_str());
        std::fflush(stderr);
    }

    peer_fd_ = pfd;
    if (!loop_.AddFd(peer_fd_, EPOLLIN | EPOLLRDHUP,
                     [this](uint32_t events) { OnPeerReadable(events); })) {
        ::close(peer_fd_);
        peer_fd_ = -1;
        ReportError("Failed To Register TCP Media Socket");
    }
}

void RtpTcpPassiveReceiver::OnPeerReadable(uint32_t events) {
    DeliverAndContinue(/*read_socket=*/true, events);
}

void RtpTcpPassiveReceiver::OnDrainTimer() {
    drain_timer_id_ = 0;
    DeliverAndContinue(/*read_socket=*/false, 0);
}

void RtpTcpPassiveReceiver::DeliverAndContinue(bool read_socket, uint32_t events) {
    if (peer_fd_ < 0) {
        return;
    }

    DestroyGuard guard(destroyed_flag_);

    // Swap reusable flat buffers onto stack locals so self-destruction inside on_payload_ is 100% UAF-safe
    // while avoiding per-packet heap allocations on the hot path.
    std::vector<uint8_t> local_bytes;
    std::vector<std::pair<size_t, size_t>> local_spans;
    local_bytes.swap(batch_bytes_);
    local_spans.swap(batch_spans_);
    local_bytes.clear();
    local_spans.clear();

    auto restore_buffers = [&]() {
        if (!guard.destroyed) {
            local_bytes.clear();
            local_spans.clear();
            batch_bytes_.swap(local_bytes);
            batch_spans_.swap(local_spans);
        }
    };

    auto collect = [&](const uint8_t* frame_data, size_t frame_len) {
        const size_t off = local_bytes.size();
        local_bytes.insert(local_bytes.end(), frame_data, frame_data + frame_len);
        local_spans.emplace_back(off, frame_len);
    };

    const char* framer_error = nullptr;
    bool peer_eof = false;
    bool read_error = false;

    auto check_status = [&](Rfc4571Status st) {
        if (st == Rfc4571Status::FrameTooShort) {
            framer_error = "RFC4571 Frame Too Short";
        } else if (st == Rfc4571Status::BufferOverflow) {
            framer_error = "RFC4571 Buffer Overflow";
        }
    };

    // 1. Drain any buffered frames (or immediately detectable framing errors) from a previous tick first.
    if (framer_.has_pending_drain()) {
        check_status(framer_.Drain(collect, max_frames_per_tick_));
    }

    // 2. Read new bytes from TCP socket up to per-tick byte & frame budgets.
    if (read_socket && framer_error == nullptr && local_spans.size() < max_frames_per_tick_) {
        constexpr size_t kMaxReadBytesPerTick = 256 * 1024;
        uint8_t tmp[16384];
        size_t total_read = 0;

        while (total_read < kMaxReadBytesPerTick && local_spans.size() < max_frames_per_tick_) {
            const ssize_t n = ::recv(peer_fd_, tmp, sizeof(tmp), 0);
            if (n > 0) {
                total_read += static_cast<size_t>(n);
                const size_t remaining = max_frames_per_tick_ - local_spans.size();
                check_status(framer_.Feed(tmp, static_cast<size_t>(n), collect, remaining));
                if (framer_error != nullptr) {
                    break;
                }
            } else if (n == 0) {
                peer_eof = true;
                break;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                read_error = true;
                break;
            }
        }
    }

    // 3. Dispatch extracted frames after framer_ mutation is complete.
    // Keep a stack copy of on_payload_ so self-destruction inside the callback never frees its own closure mid-call.
    PayloadCallback payload_cb = on_payload_;
    for (const auto& span : local_spans) {
        RtpPacketView pkt{};
        if (!ParseRtpPacket(local_bytes.data() + span.first, span.second, pkt)) {
            ++stats_.bad_packets;
            restore_buffers();
            ReportError("Malformed RTP Frame");
            return;
        }
        if (expected_ssrc_ != 0 && pkt.ssrc != expected_ssrc_) {
            ++stats_.ssrc_mismatches;
            continue;
        }
        ++stats_.total_received;
        if (payload_cb) {
            payload_cb(pkt.seq, pkt.timestamp, pkt.payload, pkt.payload_len);
            if (guard.destroyed || peer_fd_ < 0) {
                restore_buffers();
                return;
            }
        }
    }

    restore_buffers();

    // 4. Handle framing / socket errors or schedule/cancel continuation drain timer.
    if (framer_error != nullptr) {
        ReportError(framer_error);
        return;
    }
    if (read_error) {
        ReportError("TCP Read Error");
        return;
    }
    if (peer_eof) {
        ReportError("Peer Closed TCP");
        return;
    }
    if ((events & EPOLLERR) != 0) {
        ReportError("TCP Socket Error");
        return;
    }
    if (framer_.has_pending_drain()) {
        ScheduleDrainTimer();
    } else {
        CancelDrainTimer();
    }
}

void RtpTcpPassiveReceiver::ScheduleDrainTimer() {
    if (drain_timer_id_ != 0 || peer_fd_ < 0) {
        return;
    }
    drain_timer_id_ = loop_.RunAfter(1, [this]() { OnDrainTimer(); });
}

void RtpTcpPassiveReceiver::CancelDrainTimer() {
    if (drain_timer_id_ != 0) {
        loop_.CancelTimer(drain_timer_id_);
        drain_timer_id_ = 0;
    }
}

void RtpTcpPassiveReceiver::ReportError(const char* reason) {
    if (error_reported_) {
        return;
    }
    error_reported_ = true;
    ErrorCallback cb = on_error_;
    Stop();
    if (cb) {
        cb(reason);
    }
}

} // namespace gb28181
