#pragma once

#include "reactor/event_loop.h"
#include "rtp/rtp_receiver.h"
#include "rtp/rtp_reorder.h"

#include <cstddef>
#include <cstdint>

namespace gb28181 {

class RtpUdpReceiver : public IRtpReceiver {
public:
    // expected_ssrc == 0 disables SSRC filtering; non-zero drops packets with other SSRCs
    RtpUdpReceiver(EventLoop& loop,
                   uint16_t port,
                   uint32_t expected_ssrc,
                   RtpReorderBuffer::OrderedCallback on_ordered,
                   size_t reorder_window = 64,
                   uint64_t reorder_timeout_ms = 40,
                   int recv_buf_bytes = 4 * 1024 * 1024);
    ~RtpUdpReceiver() override;

    RtpUdpReceiver(const RtpUdpReceiver&) = delete;
    RtpUdpReceiver& operator=(const RtpUdpReceiver&) = delete;

    bool Start() override;
    void Stop() override;

    void SetExpectedSsrc(uint32_t ssrc) override {
        if (ssrc != expected_ssrc_) {
            expected_ssrc_ = ssrc;
            reorder_.Reset();
        }
    }

    int fd() const { return fd_; }
    uint16_t port() const { return port_; }
    RtpReceiverStats Stats() const override {
        const auto& r = reorder_.stats();
        RtpReceiverStats out;
        out.total_received = r.total_received;
        out.reordered_recovered = r.reordered_recovered;
        out.lost_packets = r.lost_packets;
        out.bad_packets = bad_packets_;
        out.ssrc_mismatches = ssrc_mismatches_;
        return out;
    }
    const RtpReorderStats& stats() const { return reorder_.stats(); }
    uint64_t bad_packets() const { return bad_packets_; }
    uint64_t ssrc_mismatches() const { return ssrc_mismatches_; }

private:
    void OnReadable();

    EventLoop& loop_;
    uint16_t port_{0};
    uint32_t expected_ssrc_{0};
    uint64_t poll_interval_ms_{10};
    int recv_buf_bytes_{4 * 1024 * 1024};
    int fd_{-1};
    TimerId timer_id_{0};
    RtpReorderBuffer reorder_;
    bool* destroyed_flag_{nullptr};
    uint64_t bad_packets_{0};
    uint64_t ssrc_mismatches_{0};
};

} // namespace gb28181
