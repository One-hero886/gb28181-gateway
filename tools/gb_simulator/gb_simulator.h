#pragma once

#include "ps_rtp_packetizer.h"
#include "reactor/event_loop.h"
#include "sip/sip_message.h"

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <vector>

namespace gb28181 {

struct GbSimulatorConfig {
    std::string server_ip{"127.0.0.1"};
    uint16_t server_port{5060};
    std::string server_id{"34020000002000000001"};
    std::string realm{"3402000000"};
    std::string device_id{"34020000001320000001"};
    std::string password;

    std::string ps_file;
    uint32_t fps{25};
    uint16_t start_seq{0};
    uint32_t reorder_pct{0};
    uint32_t loss_pct{0};
    uint32_t seed{42};
    size_t max_payload_bytes{1380};

    uint64_t keepalive_interval_ms{30000};
    uint64_t register_retry_ms{1000};
    bool no_rtp{false};
    uint64_t stop_after_ms{0};
};

struct GbSimulatorStats {
    uint64_t register_sent{0};
    uint64_t auth_challenges{0};
    uint64_t registered_count{0};
    uint64_t keepalives_sent{0};
    uint64_t keepalive_oks{0};
    uint64_t invites_received{0};
    uint64_t acks_received{0};
    uint64_t byes_received{0};
    uint64_t cancels_received{0};
    uint64_t rtp_packets_sent{0};
    uint64_t rtp_bytes_sent{0};
    bool registered{false};
    bool active_streaming{false};
};

bool ParseSimulatorCliArgs(int argc,
                           char** argv,
                           GbSimulatorConfig& config,
                           bool& show_help,
                           std::string& err);

class GbSimulator {
public:
    GbSimulator(EventLoop& loop, GbSimulatorConfig config);
    ~GbSimulator();

    GbSimulator(const GbSimulator&) = delete;
    GbSimulator& operator=(const GbSimulator&) = delete;
    GbSimulator(GbSimulator&&) = delete;
    GbSimulator& operator=(GbSimulator&&) = delete;

    // Optional in-memory PS packs override (used by unit tests instead of reading ps_file).
    void SetPsPacks(std::vector<std::vector<uint8_t>> packs);

    bool Start(std::string* err = nullptr);
    void Stop();

    uint16_t local_port() const { return local_port_; }
    const GbSimulatorStats& stats() const { return stats_; }

private:
    struct MediaSession {
        bool active{false};
        bool streaming{false};
        std::string call_id;
        std::string to_tag;
        std::string dst_ip;
        uint16_t dst_port{0};
        uint32_t ssrc{100000001u};
        uint16_t rtp_seq{0};
        uint32_t rtp_ts{0};
        size_t pack_cursor{0};
        uint64_t loop_count{0};
        uint32_t burst_index{0};
    };

    void OnReadable();
    void HandleMessage(const SipMessage& msg, const sockaddr_in& peer);
    void HandleResponse(const SipMessage& msg);
    void HandleInvite(const SipMessage& msg, const sockaddr_in& peer);
    void HandleAck(const SipMessage& msg);
    void HandleByeOrCancel(const SipMessage& msg, const sockaddr_in& peer, bool is_cancel);

    void SendRegister(const std::string& auth_header);
    void SendKeepalive();
    void StartRtpPacing();
    void StopRtpPacing();
    void SendNextRtpBurst();
    size_t PacksPerBurst() const;
    bool SendDatagram(int sock_fd, const std::string& ip, uint16_t port, const void* data, size_t len);
    std::string NextBranch();

    EventLoop& loop_;
    GbSimulatorConfig config_;
    std::vector<std::vector<uint8_t>> ps_packs_;
    int64_t ps_loop_duration_90k_{0};
    std::vector<char> recv_buf_;

    int fd_{-1};
    int rtp_fd_{-1};
    std::string local_ip_{"127.0.0.1"};
    uint16_t local_port_{0};
    uint16_t rtp_local_port_{0};

    std::string reg_call_id_;
    std::string reg_from_tag_;
    uint32_t reg_cseq_{0};
    bool last_register_had_auth_{false};
    uint32_t keepalive_cseq_{0};
    uint32_t keepalive_sn_{0};
    uint64_t branch_seq_{1};
    uint64_t to_tag_seq_{1};

    TimerId register_retry_timer_{0};
    TimerId keepalive_timer_{0};
    TimerId rtp_timer_{0};
    TimerId stop_after_timer_{0};

    MediaSession media_;
    GbSimulatorStats stats_;
};

} // namespace gb28181
