#pragma once

#include "reactor/event_loop.h"
#include "rtp/rfc4571_framer.h"
#include "rtp/rtp_receiver.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace gb28181 {

class RtpTcpPassiveReceiver : public IRtpReceiver {
public:
    using PayloadCallback = std::function<void(uint16_t seq, uint32_t ts,
                                               const uint8_t* payload, size_t len)>;
    using ErrorCallback = std::function<void(const char* reason)>;

    RtpTcpPassiveReceiver(EventLoop& loop,
                          uint16_t port,
                          uint32_t expected_ssrc,
                          PayloadCallback on_payload,
                          ErrorCallback on_error,
                          std::string expected_peer_ip = "",
                          int recv_buf_bytes = 4 * 1024 * 1024,
                          size_t max_frames_per_tick = 256,
                          std::string bind_ip = "0.0.0.0");
    ~RtpTcpPassiveReceiver() override;

    RtpTcpPassiveReceiver(const RtpTcpPassiveReceiver&) = delete;
    RtpTcpPassiveReceiver& operator=(const RtpTcpPassiveReceiver&) = delete;

    bool Start() override;
    void Stop() override;
    void SetExpectedSsrc(uint32_t ssrc) override;

    uint16_t port() const { return port_; }
    RtpReceiverStats Stats() const override { return stats_; }

    int listen_fd() const { return listen_fd_; }
    int peer_fd() const { return peer_fd_; }
    const std::string& peer_ip() const { return peer_ip_; }

private:
    void OnAccept();
    void OnPeerReadable(uint32_t events);
    void OnDrainTimer();
    void DeliverAndContinue(bool read_socket, uint32_t events);
    void ScheduleDrainTimer();
    void CancelDrainTimer();
    void ReportError(const char* reason);

    EventLoop& loop_;
    uint16_t port_{0};
    uint32_t expected_ssrc_{0};
    PayloadCallback on_payload_;
    ErrorCallback on_error_;
    std::string expected_peer_ip_;
    int recv_buf_bytes_{4 * 1024 * 1024};
    size_t max_frames_per_tick_{256};
    std::string bind_ip_{"0.0.0.0"};

    int listen_fd_{-1};
    int peer_fd_{-1};
    std::string peer_ip_;
    TimerId drain_timer_id_{0};
    Rfc4571Framer framer_;
    std::vector<uint8_t> batch_bytes_;
    std::vector<std::pair<size_t, size_t>> batch_spans_;
    RtpReceiverStats stats_;
    bool error_reported_{false};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
